/*
 * mem_integrity.c - guest memory / register integrity stress.  Written for the R2 regression "a Wine object-pointer slot reads 0x3ff0000000000000".
 *
 * PROCS processes x THREADS threads (+1 /dev/zero hog thread per process, so the single CPU lease stays contended).  Every thread continually runs
 * randomised operations whose results are fully predictable and checks them word by word:
 *   fill      private anonymous regions hold per-page, per-word, per-generation patterns; rewrite subsets, verify everything
 *   prot      mprotect PROT_NONE / write-only / read-only / middle-page splits, back to RW, contents must be intact
 *   dontneed  madvise(DONTNEED) must give zero-fill; mmap(MAP_FIXED) over a range and a fresh remap must be zero
 *   mremap    grow (maybe move) and shrink; old content intact, new pages zero
 *   shared    memfd mapped MAP_SHARED twice (alias) and MAP_PRIVATE: coherence between the views, COW isolation, fork with writes from both sides
 *   fork      fork with COW writes from child and parent, both verified, the child's writes must not leak back
 *   global    one region shared by all threads of the process; each thread owns every THREADS-th word of every page (concurrent faults and writes on
 *             the same pages), plus fork from one thread while the others write, plus mprotect RW<->RWX toggling under the writers
 *   ctx       Wine-style context games: SIGUSR2 handler edits ucontext (r12/r13, xmm0) and sigreturn must install exactly those edits while keeping every untouched
 *             register; FS/GS base (arch_prctl) and a TLS word per thread must survive syscalls, faults, yields, sleeps and fork; a SIGSEGV on a PROT_NONE page whose
 *             handler restores RW and resumes must re-execute the store
 *   regs      AVX ymm0-15 + x87 st0-7 + mxcsr loaded with per-thread patterns, then a syscall / page fault / yield / sleep / signal (a handler clobbering all
 *             of them) / fork, then read back: register state must survive (an FP value in an integer slot is what xstate corruption looks like)
 * A mismatch is reported once per page on stderr with: address, word index, expected and actual 8 bytes, the region kind, the page's /proc/self/maps line, a
 * re-read after 1 ms, the same word read through /proc/self/mem (the kernel's view of the page: if it differs from the user view the native mapping is
 * stale, if both differ the page content itself is wrong), the number of bad words in the page, and the thread's last 24 operations.  Exit 1 on any mismatch.
 *
 *   gcc -O2 -static -pthread -o mem_integrity mem_integrity.c && ./mem_integrity [seconds=60] [threads=16] [procs=2] [opmask=0xffff] [seed]
 *   opmask bits: 0 fill 1 prot 2 dontneed 3 munmap 4 mremap 5 shared 6 fork 7 global 8 regs 9 hog 10 ctx 11 wprot 12 edit 13 suspend 14 signals 15 audio
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef uint64_t u64;
typedef uint32_t u32;
#define PG 4096ul
#define WPP 512u                  /* words per page */
#define MAXP 1024u                /* max pages of a private region (mremap growth) */
#define NREG 4
#define HN 24
#define MAXREPORTS 40

struct shared_stats {
	volatile u64 mismatches, reports, child_fail, forks, regs_checks, thread_fail;
	volatile u64 ops[16];
	volatile int stop;
};
static struct shared_stats *S;
static int nthreads = 16, nprocs = 2;
static u64 opmask = 0xffff, deadline_ns, base_seed = 1;

static u64 now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec;
}
static inline u64 mix(u64 x)
{
	x += 0x9E3779B97F4A7C15ull;
	x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
	x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
	return x ^ (x >> 31);
}
static inline u64 pat(u64 seed, u32 page, u32 word, u32 gen)
{
	u64 v = mix(seed ^ ((u64)page << 40) ^ ((u64)gen << 12) ^ word);

	return v ? v : 1;
}

enum { K_PRIV = 0, K_SHM = 1 };
struct reg {
	char *base;
	u32 np;
	u32 gen[MAXP];
	unsigned char zero[MAXP];
	u64 seed;
};
struct shreg {                      /* memfd regions: shared view A, alias B, private view P */
	int fd;
	u32 np;
	char *a, *b, *p;
	u32 fgen[64];                   /* generation the FILE holds per page */
	u32 pgen[64];                   /* generation the private view wrote itself (0 = still sees the file) */
	u64 seed;
};
struct W {
	int id, proc;
	u64 rng, seed;
	struct reg reg[NREG];
	struct shreg sh;
	u32 g, gglobal[256];
	char hist[HN][112];
	unsigned hn;
	char *buf;                      /* report scratch */
};
static __thread struct W *cur;

static u64 rnd(struct W *w)
{
	w->rng ^= w->rng << 13; w->rng ^= w->rng >> 7; w->rng ^= w->rng << 17;
	return w->rng;
}
static void hist(struct W *w, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(w->hist[w->hn % HN], sizeof(w->hist[0]), fmt, ap);
	va_end(ap);
	w->hn++;
}

/* ---- reporting ---- */
static const char *kindname(struct W *w, void *addr)
{
	unsigned i;
	char *a = addr;

	for (i = 0; i < NREG; i++)
		if (a >= w->reg[i].base && a < w->reg[i].base + w->reg[i].np * PG)
			return "private-anon";
	if (w->sh.a && a >= w->sh.a && a < w->sh.a + w->sh.np * PG) return "memfd-shared-A";
	if (w->sh.b && a >= w->sh.b && a < w->sh.b + w->sh.np * PG) return "memfd-shared-alias-B";
	if (w->sh.p && a >= w->sh.p && a < w->sh.p + w->sh.np * PG) return "memfd-private-COW";
	return "global-or-other";
}
static void maps_line(void *addr, char *out, size_t n)
{
	static __thread char buf[1 << 16];
	int fd = open("/proc/self/maps", O_RDONLY);
	ssize_t r, tot = 0;
	char *p, *e;
	unsigned long a = (unsigned long)addr;

	out[0] = 0;
	if (fd < 0) return;
	while (tot < (ssize_t)sizeof(buf) - 1 && (r = read(fd, buf + tot, sizeof(buf) - 1 - tot)) > 0) tot += r;
	close(fd);
	buf[tot > 0 ? tot : 0] = 0;
	for (p = buf; *p; p = e ? e + 1 : p + strlen(p)) {
		unsigned long lo, hi;

		e = strchr(p, '\n');
		if (sscanf(p, "%lx-%lx", &lo, &hi) == 2 && a >= lo && a < hi) {
			size_t l = e ? (size_t)(e - p) : strlen(p);

			if (l >= n) l = n - 1;
			memcpy(out, p, l); out[l] = 0;
			return;
		}
	}
	snprintf(out, n, "(address not in /proc/self/maps)");
}
static void report(struct W *w, void *wordaddr, u32 widx, u64 exp, u64 act, const char *what, const char *page_bad)
{
	volatile u64 *p = wordaddr;
	u64 again, viamem = ~0ull;
	char maps[160], *b = w->buf;
	size_t n = 0, cap = 8192;
	int fd, i;
	u64 rep = __atomic_add_fetch(&S->reports, 1, __ATOMIC_SEQ_CST);

	__atomic_add_fetch(&S->mismatches, 1, __ATOMIC_SEQ_CST);
	if (rep > MAXREPORTS) {
		if (rep == MAXREPORTS + 1) { S->stop = 1; }
		return;
	}
	usleep(1000);
	again = *p;
	fd = open("/proc/self/mem", O_RDONLY);
	if (fd >= 0) {
		if (pread(fd, &viamem, 8, (off_t)(unsigned long)wordaddr) != 8) viamem = 0xdeadbeefdeadbeefull;
		close(fd);
	}
	maps_line(wordaddr, maps, sizeof(maps));
	n += (size_t)snprintf(b + n, cap - n, "MISMATCH #%llu pid=%d tid=%ld proc=%d thread=%d op=%s\n  addr=%p (page %p word %u) kind=%s\n  expected=%016llx actual=%016llx%s\n"
			      "  reread-after-1ms=%016llx  via-/proc/self/mem=%016llx  %s\n  maps: %s\n  page: %s\n  history (oldest first):\n",
			      (unsigned long long)rep, getpid(), (long)syscall(SYS_gettid), w->proc, w->id, what, wordaddr, (void *)((unsigned long)wordaddr & ~(PG - 1)), widx,
			      kindname(w, wordaddr), (unsigned long long)exp, (unsigned long long)act,
			      act == 0x3ff0000000000000ull ? "  [actual is the double 1.0]" : (act == 0 ? "  [actual is ZERO]" : ""),
			      (unsigned long long)again, (unsigned long long)viamem,
			      viamem == exp ? "(kernel view is CORRECT: the user mapping is stale/wrong)" : (viamem == act ? "(kernel view == user view: the page content itself is wrong)" : "(kernel view differs from both)"),
			      maps, page_bad);
	for (i = 0; i < HN; i++) {
		unsigned k = (w->hn + (unsigned)i) % HN;

		if (w->hn < HN && k >= w->hn) continue;
		n += (size_t)snprintf(b + n, cap - n, "    %s\n", w->hist[k]);
	}
	if (write(2, b, n) < 0) { }
}

/* ---- pattern fill / verify over a private region ---- */
static void fill_page(struct reg *r, u32 i, u32 gen)
{
	volatile u64 *p = (volatile u64 *)(r->base + (size_t)i * PG);
	u32 k;

	for (k = 0; k < WPP; k++) p[k] = pat(r->seed, i, k, gen);
#ifdef MI_SELFTEST_CORRUPT	/* detector self-test: plant an FP 1.0 in one object-pointer-like slot now and then */
	if ((gen % 5003) == 17) p[7] = 0x3ff0000000000000ull;
#endif
	r->gen[i] = gen; r->zero[i] = 0;
}
static int verify_page_words(struct W *w, volatile u64 *p, u64 seed, u32 i, u32 gen, int zero, const char *what)
{
	u32 k, bad = 0, first = 0;
	u64 fe = 0, fa = 0;

	for (k = 0; k < WPP; k++) {
		u64 e = zero ? 0 : pat(seed, i, k, gen), a = p[k];

		if (a != e) { if (!bad) { first = k; fe = e; fa = a; } bad++; }
	}
	if (bad) {
		char pb[48];

		snprintf(pb, sizeof pb, "%u of %u words wrong", bad, WPP);
		report(w, (void *)&p[first], first, fe, fa, what, pb);
	}
	return bad != 0;
}
static int verify_range(struct W *w, struct reg *r, u32 lo, u32 hi, const char *what)
{
	int bad = 0;
	u32 i;

	for (i = lo; i < hi; i++)
		bad |= verify_page_words(w, (volatile u64 *)(r->base + (size_t)i * PG), r->seed, i, r->gen[i], r->zero[i], what);
	return bad;
}
static void pick(struct W *w, struct reg *r, u32 *lo, u32 *hi)
{
	u32 len = 1 + (u32)(rnd(w) % (r->np < 16 ? r->np : 16)), s = (u32)(rnd(w) % (r->np - len + 1));

	*lo = s; *hi = s + len;
}
static void *map_anon(size_t pages)
{
	void *p = mmap(NULL, pages * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	return p == MAP_FAILED ? NULL : p;
}

/* ---- operations ---- */
static void op_fill(struct W *w)
{
	struct reg *r = &w->reg[rnd(w) % NREG];
	u32 i, n = 0;

	for (i = 0; i < r->np; i++)
		if (rnd(w) & 1) { fill_page(r, i, ++w->g); n++; }
	hist(w, "fill reg@%p np=%u rewrote %u pages gen<=%u", (void *)r->base, r->np, n, w->g);
	verify_range(w, r, 0, r->np, "fill/verify-all");
	r = &w->reg[rnd(w) % NREG];
	verify_range(w, r, 0, r->np, "fill/verify-other");
}
static void op_prot(struct W *w)
{
	struct reg *r = &w->reg[rnd(w) % NREG];
	u32 lo, hi, i, v = (u32)(rnd(w) % 5);
	char *a;
	size_t len;

	pick(w, r, &lo, &hi);
	a = r->base + (size_t)lo * PG; len = (size_t)(hi - lo) * PG;
	switch (v) {
	case 0:
		hist(w, "prot NONE pages %u..%u then RW", lo, hi);
		mprotect(a, len, PROT_NONE);
		sched_yield();
		mprotect(a, len, PROT_READ | PROT_WRITE);
		verify_range(w, r, lo, hi, "prot/none-roundtrip");
		break;
	case 1:
		hist(w, "prot WRITE-ONLY pages %u..%u: write gen, then RW", lo, hi);
		mprotect(a, len, PROT_WRITE);
		for (i = lo; i < hi; i++) fill_page(r, i, ++w->g);
		mprotect(a, len, PROT_READ | PROT_WRITE);
		verify_range(w, r, lo, hi, "prot/write-only");
		break;
	case 2:
		hist(w, "prot READ-ONLY pages %u..%u: read, RW, write", lo, hi);
		mprotect(a, len, PROT_READ);
		verify_range(w, r, lo, hi, "prot/read-only-read");
		mprotect(a, len, PROT_READ | PROT_WRITE);
		for (i = lo; i < hi; i++) fill_page(r, i, ++w->g);
		verify_range(w, r, lo, hi, "prot/read-only-then-write");
		break;
	case 3:
		if (hi - lo < 3) { hist(w, "prot split skipped"); break; }
		hist(w, "prot NONE middle page %u of %u..%u, RW again", lo + 1, lo, hi);
		mprotect(a + PG, PG, PROT_NONE);
		verify_range(w, r, lo, lo + 1, "prot/split-before");
		verify_range(w, r, lo + 2, hi, "prot/split-after");
		mprotect(a + PG, PG, PROT_READ | PROT_WRITE);
		verify_range(w, r, lo, hi, "prot/split-restored");
		break;
	default:
		hist(w, "prot RWX toggle pages %u..%u", lo, hi);
		mprotect(a, len, PROT_READ | PROT_WRITE | PROT_EXEC);
		verify_range(w, r, lo, hi, "prot/rwx");
		mprotect(a, len, PROT_READ | PROT_WRITE);
		for (i = lo; i < hi; i++) if (rnd(w) & 1) fill_page(r, i, ++w->g);
		verify_range(w, r, lo, hi, "prot/rwx-back");
		break;
	}
}
static void op_dontneed(struct W *w)
{
	struct reg *r = &w->reg[rnd(w) % NREG];
	u32 lo, hi, i;

	pick(w, r, &lo, &hi);
	hist(w, "madvise DONTNEED pages %u..%u (must read zero)", lo, hi);
	madvise(r->base + (size_t)lo * PG, (size_t)(hi - lo) * PG, MADV_DONTNEED);
	for (i = lo; i < hi; i++) r->zero[i] = 1;
	verify_range(w, r, lo, hi, "dontneed/zero-fill");
	for (i = lo; i < hi; i++) if (rnd(w) & 1) fill_page(r, i, ++w->g);
	verify_range(w, r, lo, hi, "dontneed/refill");
}
static void op_munmap(struct W *w)
{
	struct reg *r = &w->reg[rnd(w) % NREG];
	u32 lo, hi, i;

	if (rnd(w) & 1) {
		pick(w, r, &lo, &hi);
		hist(w, "mmap MAP_FIXED over pages %u..%u (must read zero)", lo, hi);
		if (mmap(r->base + (size_t)lo * PG, (size_t)(hi - lo) * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) { hist(w, "  (failed)"); return; }
		for (i = lo; i < hi; i++) r->zero[i] = 1;
		verify_range(w, r, lo, hi, "munmap/fixed-zero");
	} else {
		void *nb;

		hist(w, "munmap whole region %p np=%u, fresh mmap (must read zero)", (void *)r->base, r->np);
		munmap(r->base, (size_t)r->np * PG);
		nb = map_anon(r->np);
		if (!nb) { hist(w, "  (mmap failed)"); r->base = map_anon(1); r->np = 1; r->zero[0] = 1; return; }
		r->base = nb;
		for (i = 0; i < r->np; i++) r->zero[i] = 1;
		verify_range(w, r, 0, r->np, "munmap/fresh-zero");
	}
	for (i = 0; i < r->np; i++) if (rnd(w) & 1) fill_page(r, i, ++w->g);
	verify_range(w, r, 0, r->np, "munmap/refill");
}
static void op_mremap(struct W *w)
{
	struct reg *r = &w->reg[rnd(w) % NREG];
	u32 old = r->np, nn, i;
	void *nb;

	if (old * 2 <= MAXP && (rnd(w) % 3)) nn = old * 2; else nn = old > 8 ? old / 2 : old;
	if (nn == old) return;
	hist(w, "mremap %p np %u -> %u (MAYMOVE)", (void *)r->base, old, nn);
	nb = mremap(r->base, (size_t)old * PG, (size_t)nn * PG, MREMAP_MAYMOVE);
	if (nb == MAP_FAILED) { hist(w, "  (mremap failed errno %d)", errno); return; }
	r->base = nb; r->np = nn;
	for (i = old; i < nn; i++) r->zero[i] = 1;
	verify_range(w, r, 0, nn, "mremap/content");
	for (i = 0; i < nn; i++) if (rnd(w) & 1) fill_page(r, i, ++w->g);
	verify_range(w, r, 0, nn, "mremap/refill");
}

/* fork: COW from both sides */
static void child_fail_exit(struct W *w, int bad)
{
	(void)w;
	if (bad) __atomic_add_fetch(&S->child_fail, 1, __ATOMIC_SEQ_CST);
	_exit(bad ? 1 : 0);
}
static void op_fork(struct W *w)
{
	pid_t pid;
	int st = 0, bad = 0, parent_first = (int)(rnd(w) & 1);
	unsigned i;

	hist(w, "fork (COW both sides), parent writes %s", parent_first ? "first" : "after child exit");
	__atomic_add_fetch(&S->forks, 1, __ATOMIC_SEQ_CST);
	pid = fork();
	if (pid < 0) { hist(w, "  fork failed errno %d", errno); return; }
	if (pid == 0) {
		hist(w, "CHILD of fork");
		for (i = 0; i < NREG; i++) bad |= verify_range(w, &w->reg[i], 0, w->reg[i].np, "fork/child-sees-parent-snapshot");
		for (i = 0; i < NREG; i++) {
			struct reg *r = &w->reg[i];
			u32 k;

			for (k = 0; k < r->np; k++) if (rnd(w) & 1) fill_page(r, k, ++w->g + 1000000);
			bad |= verify_range(w, r, 0, r->np, "fork/child-own-writes");
		}
		if (rnd(w) & 1) { struct reg *r = &w->reg[0]; u32 lo, hi; pick(w, r, &lo, &hi); madvise(r->base + (size_t)lo * PG, (size_t)(hi - lo) * PG, MADV_DONTNEED); }
		child_fail_exit(w, bad);
	}
	if (parent_first) {
		struct reg *r = &w->reg[rnd(w) % NREG];
		u32 k;

		for (k = 0; k < r->np; k++) if (rnd(w) & 1) fill_page(r, k, ++w->g);
		verify_range(w, r, 0, r->np, "fork/parent-own-writes");
	}
	if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		__atomic_add_fetch(&S->thread_fail, 1, __ATOMIC_SEQ_CST);
		fprintf(stderr, "FORK child pid %d abnormal status 0x%x (proc %d thread %d)\n", pid, st, w->proc, w->id);
	}
	for (i = 0; i < NREG; i++) verify_range(w, &w->reg[i], 0, w->reg[i].np, "fork/parent-after-child (child writes must not leak)");
}

/* memfd shared / alias / private views */
static void sh_expect_file(struct W *w, u32 i, const char *what, char *view, int check_private)
{
	struct shreg *s = &w->sh;
	u32 gen = check_private && s->pgen[i] ? s->pgen[i] : s->fgen[i];
	u64 seed = check_private && s->pgen[i] ? s->seed ^ 0x77 : s->seed;

	if (!gen) { verify_page_words(w, (volatile u64 *)(view + (size_t)i * PG), seed, i, 0, 1, what); return; }
	verify_page_words(w, (volatile u64 *)(view + (size_t)i * PG), seed, i, gen, 0, what);
}
static void sh_verify_all(struct W *w, const char *tag)
{
	struct shreg *s = &w->sh;
	u32 i;
	char what[64];

	for (i = 0; i < s->np; i++) {
		snprintf(what, sizeof what, "shared/%s/A", tag); sh_expect_file(w, i, what, s->a, 0);
		snprintf(what, sizeof what, "shared/%s/alias-B", tag); sh_expect_file(w, i, what, s->b, 0);
		snprintf(what, sizeof what, "shared/%s/private-P", tag); sh_expect_file(w, i, what, s->p, 1);
	}
}
static void sh_write_file(struct W *w, u32 i, char *view)
{
	struct shreg *s = &w->sh;
	volatile u64 *p = (volatile u64 *)(view + (size_t)i * PG);
	u32 k, g = ++w->g;

	for (k = 0; k < WPP; k++) p[k] = pat(s->seed, i, k, g);
	s->fgen[i] = g;
}
static void sh_write_private(struct W *w, u32 i)
{
	struct shreg *s = &w->sh;
	volatile u64 *p = (volatile u64 *)(s->p + (size_t)i * PG);
	u32 k, g = ++w->g;

	for (k = 0; k < WPP; k++) p[k] = pat(s->seed ^ 0x77, i, k, g);
	s->pgen[i] = g;
}
static void op_shared(struct W *w)
{
	struct shreg *s = &w->sh;
	u32 i, v = (u32)(rnd(w) % 6);

	switch (v) {
	case 0: case 1:
		i = (u32)(rnd(w) % s->np);
		hist(w, "shared: write page %u via %s, verify A/B/P", i, v ? "alias B" : "A");
		sh_write_file(w, i, v ? s->b : s->a);
		sh_verify_all(w, "write-file");
		break;
	case 2:
		i = (u32)(rnd(w) % s->np);
		hist(w, "shared: COW write page %u via private view P (file must not change)", i);
		sh_write_private(w, i);
		sh_verify_all(w, "cow-write");
		break;
	case 3:
		i = (u32)(rnd(w) % s->np);
		hist(w, "shared: madvise DONTNEED page %u of P (reverts to the file)", i);
		madvise(s->p + (size_t)i * PG, PG, MADV_DONTNEED);
		s->pgen[i] = 0;
		sh_verify_all(w, "p-dontneed");
		break;
	case 4: {
		pid_t pid;
		int st = 0, bad = 0;
		u32 half = s->np / 2;

		hist(w, "shared: fork; child writes file pages <%u via A and COWs P pages >=%u", half, half);
		__atomic_add_fetch(&S->forks, 1, __ATOMIC_SEQ_CST);
		pid = fork();
		if (pid < 0) { hist(w, "  fork failed"); break; }
		if (pid == 0) {
			struct shreg save = *s;

			for (i = 0; i < s->np; i++) {            /* child first sees everything the parent had */
				char what[48];

				snprintf(what, sizeof what, "shared/fork-child-A"); sh_expect_file(w, i, what, s->a, 0);
				snprintf(what, sizeof what, "shared/fork-child-P"); sh_expect_file(w, i, what, s->p, 1);
			}
			for (i = 0; i < half; i++) sh_write_file(w, i, s->a);                     /* shared: parent must see it */
			for (i = half; i < s->np; i++) if (rnd(w) & 1) sh_write_private(w, i);   /* private: parent must NOT see it */
			(void)save;
			for (i = 0; i < s->np; i++) {
				char what[48];

				snprintf(what, sizeof what, "shared/fork-child-after"); sh_expect_file(w, i, what, s->b, 0);
				sh_expect_file(w, i, what, s->p, 1);
			}
			child_fail_exit(w, 0);
		}
		if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) { __atomic_add_fetch(&S->thread_fail, 1, __ATOMIC_SEQ_CST); bad = 1; }
		(void)bad;
		for (i = 0; i < half; i++) s->fgen[i] = 0;               /* unknown generation (the child's counter): re-derive by trial below */
		/* the child used its own copy of w->g, so find which generation the file now holds: it must be one of a small set */
		for (i = 0; i < half; i++) {
			u32 g; int found = 0;
			volatile u64 *p = (volatile u64 *)(s->a + (size_t)i * PG);

			for (g = w->g + 1; g <= w->g + 4 * 64 + 2 && !found; g++) {
				u32 k, ok = 1;

				for (k = 0; k < 8 && ok; k++) ok = p[k * 61 % WPP] == pat(s->seed, i, k * 61 % WPP, g);
				if (ok) { s->fgen[i] = g; found = 1; }
			}
			if (!found) {
				report(w, (void *)p, 0, pat(s->seed, i, 0, w->g + 1), p[0], "shared/fork-parent: child's shared write not visible (no generation matches)", "-");
			}
		}
		w->g += 4 * 64 + 4;
		sh_verify_all(w, "fork-parent-after");
		break;
	}
	default:
		hist(w, "shared: verify only");
		sh_verify_all(w, "verify");
		break;
	}
}

/* global region shared by all threads of a process */
static char *Gbase;
static u32 Gnp = 256;
static u64 Gseed;
static void g_write_own(struct W *w, u32 i)
{
	volatile u64 *p = (volatile u64 *)(Gbase + (size_t)i * PG);
	u32 k, g = ++w->gglobal[i] ? w->gglobal[i] : 1;

	for (k = (u32)w->id; k < WPP; k += (u32)nthreads) p[k] = pat(Gseed ^ (u64)w->id, i, k, g);
}
static int g_verify_own(struct W *w, u32 i, const char *what)
{
	volatile u64 *p = (volatile u64 *)(Gbase + (size_t)i * PG);
	u32 k, g = w->gglobal[i], bad = 0, first = 0;
	u64 fe = 0, fa = 0;

	for (k = (u32)w->id; k < WPP; k += (u32)nthreads) {
		u64 e = g ? pat(Gseed ^ (u64)w->id, i, k, g) : 0, a = p[k];

		if (a != e) { if (!bad) { first = k; fe = e; fa = a; } bad++; }
	}
	if (bad) { char pb[64]; snprintf(pb, sizeof pb, "%u of own words wrong (global region page %u)", bad, i); report(w, (void *)&p[first], first, fe, fa, what, pb); }
	return bad != 0;
}
static void op_global(struct W *w)
{
	u32 v = (u32)(rnd(w) % 8), lo = (u32)(rnd(w) % Gnp), n = 1 + (u32)(rnd(w) % 24), i;

	if (lo + n > Gnp) n = Gnp - lo;
	if (v < 4) {
		hist(w, "global: write+verify own words, pages %u..%u", lo, lo + n);
		for (i = lo; i < lo + n; i++) { g_write_own(w, i); g_verify_own(w, i, "global/own-after-write"); }
	} else if (v == 4) {
		hist(w, "global: verify own words of pages %u..%u", lo, lo + n);
		for (i = lo; i < lo + n; i++) g_verify_own(w, i, "global/own-verify");
	} else if (v == 5) {
		hist(w, "global: mprotect RWX toggle pages %u..%u under the other writers", lo, lo + n);
		mprotect(Gbase + (size_t)lo * PG, (size_t)n * PG, PROT_READ | PROT_WRITE | PROT_EXEC);
		for (i = lo; i < lo + n; i++) g_verify_own(w, i, "global/rwx");
		mprotect(Gbase + (size_t)lo * PG, (size_t)n * PG, PROT_READ | PROT_WRITE);
		for (i = lo; i < lo + n; i++) g_verify_own(w, i, "global/rwx-back");
	} else {
		pid_t pid;
		int st = 0;

		hist(w, "global: fork while the other threads write; child checks+rewrites its OWN words only");
		__atomic_add_fetch(&S->forks, 1, __ATOMIC_SEQ_CST);
		pid = fork();
		if (pid == 0) {
			int bad = 0;

			for (i = 0; i < Gnp; i++) bad |= g_verify_own(w, i, "global/fork-child-own-snapshot");
			for (i = 0; i < Gnp; i += 2) g_write_own(w, i);
			for (i = 0; i < Gnp; i += 2) bad |= g_verify_own(w, i, "global/fork-child-own-after");
			child_fail_exit(w, bad);
		}
		if (pid > 0 && (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0)) __atomic_add_fetch(&S->thread_fail, 1, __ATOMIC_SEQ_CST);
		for (i = 0; i < Gnp; i++) g_verify_own(w, i, "global/fork-parent-after (child writes must not leak)");
	}
}

/* ---- register state ---- */
static volatile int regs_ok = 1;
static void sigusr1(int sig, siginfo_t *si, void *uc)
{
	static const double junk[8] = { 9.5, 8.5, 7.5, 6.5, 5.5, 4.5, 3.5, 2.5 };
	static const unsigned mxjunk = 0x1fc0u;
	(void)sig; (void)si; (void)uc;
	/* clobber everything the interrupted code may have loaded */
	__asm__ volatile(
		"vpcmpeqd %%ymm0,%%ymm0,%%ymm0\n\t" "vmovdqa %%ymm0,%%ymm1\n\t" "vmovdqa %%ymm0,%%ymm2\n\t" "vmovdqa %%ymm0,%%ymm3\n\t"
		"vmovdqa %%ymm0,%%ymm4\n\t" "vmovdqa %%ymm0,%%ymm5\n\t" "vmovdqa %%ymm0,%%ymm6\n\t" "vmovdqa %%ymm0,%%ymm7\n\t"
		"vmovdqa %%ymm0,%%ymm8\n\t" "vmovdqa %%ymm0,%%ymm9\n\t" "vmovdqa %%ymm0,%%ymm10\n\t" "vmovdqa %%ymm0,%%ymm11\n\t"
		"vmovdqa %%ymm0,%%ymm12\n\t" "vmovdqa %%ymm0,%%ymm13\n\t" "vmovdqa %%ymm0,%%ymm14\n\t" "vmovdqa %%ymm0,%%ymm15\n\t"
		"fninit\n\t" "fldl 0(%0)\n\t" "fldl 8(%0)\n\t" "fldl 16(%0)\n\t" "fldl 24(%0)\n\t" "fldl 32(%0)\n\t" "fldl 40(%0)\n\t" "fldl 48(%0)\n\t" "fldl 56(%0)\n\t"
		"ldmxcsr %1\n\t"
		"vzeroupper\n\t"
		:: "r"(junk), "m"(mxjunk)
		: "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15",
		  "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)", "memory");
	__asm__ volatile("fninit\n\t" ::: "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)");
}

#define YL(n) "vmovdqu " #n "*32(%[in]),%%ymm" #n "\n\t"
#define YS(n) "vmovdqu %%ymm" #n "," #n "*32(%[out])\n\t"
#define YLOAD YL(0) YL(1) YL(2) YL(3) YL(4) YL(5) YL(6) YL(7) YL(8) YL(9) YL(10) YL(11) YL(12) YL(13) YL(14) YL(15)
#define YSTORE YS(0) YS(1) YS(2) YS(3) YS(4) YS(5) YS(6) YS(7) YS(8) YS(9) YS(10) YS(11) YS(12) YS(13) YS(14) YS(15)
#define XLOAD "fldl 56(%[xi])\n\t" "fldl 48(%[xi])\n\t" "fldl 40(%[xi])\n\t" "fldl 32(%[xi])\n\t" "fldl 24(%[xi])\n\t" "fldl 16(%[xi])\n\t" "fldl 8(%[xi])\n\t" "fldl 0(%[xi])\n\t"
#define XSTORE "fstpl 0(%[xo])\n\t" "fstpl 8(%[xo])\n\t" "fstpl 16(%[xo])\n\t" "fstpl 24(%[xo])\n\t" "fstpl 32(%[xo])\n\t" "fstpl 40(%[xo])\n\t" "fstpl 48(%[xo])\n\t" "fstpl 56(%[xo])\n\t"
#define CLOBBERS "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", \
		 "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)", "memory", "cc", "rcx", "r11"
#define REGS_FN(NAME, OP) \
static long NAME(const uint8_t *in, uint8_t *out, const double *xi, double *xo, unsigned mx, unsigned *mxo, void *pg, const void *ts, long tgpid, long tgtid) \
{ \
	long ret, rdi_ = (long)ts, rsi_ = 0, rdx_ = tgtid; \
	__asm__ volatile("fninit\n\t" XLOAD "ldmxcsr %[mx]\n\t" YLOAD OP YSTORE "stmxcsr %[mxo]\n\t" XSTORE \
		: "=&a"(ret), [mxo] "=&m"(*mxo), "+D"(rdi_), "+S"(rsi_), "+d"(rdx_) \
		: [in] "r"(in), [out] "r"(out), [xi] "r"(xi), [xo] "r"(xo), [mx] "m"(mx), [pg] "r"(pg), "b"(tgpid) \
		: CLOBBERS); \
	return ret; \
}
REGS_FN(regs_getppid, "mov $110,%%eax\n\tsyscall\n\t")
REGS_FN(regs_yield, "mov $24,%%eax\n\tsyscall\n\t")
REGS_FN(regs_fault, "mov (%[pg]),%%rax\n\tmovq $0x42,(%[pg])\n\tmov 8(%[pg]),%%rax\n\t")
REGS_FN(regs_sleep, "mov $35,%%eax\n\tsyscall\n\t")                                /* nanosleep(ts, NULL): rdi=ts rsi=0 */
REGS_FN(regs_signal, "mov %%ebx,%%edi\n\tmov %%edx,%%esi\n\tmov $10,%%edx\n\tmov $234,%%eax\n\tsyscall\n\t")   /* tgkill(pid,tid,SIGUSR1) */
REGS_FN(regs_fork, "mov $57,%%eax\n\tsyscall\n\t")
REGS_FN(regs_mix, "mov $110,%%eax\n\tsyscall\n\tmov (%[pg]),%%rax\n\tmovq $0x43,(%[pg])\n\tmov $24,%%eax\n\tsyscall\n\tmov $35,%%eax\n\tsyscall\n\t")

static void op_regs(struct W *w)
{
	static const struct timespec ts1 = { 0, 300000 };
	uint8_t in[512] __attribute__((aligned(32))), out[512] __attribute__((aligned(32)));
	double xi[8] __attribute__((aligned(16))), xo[8] __attribute__((aligned(16)));
	unsigned mx = 0x1f80u | ((unsigned)(rnd(w) & 3) << 13), mxo = 0, v = (unsigned)(rnd(w) % 7), k, bad = 0;
	char *pg = w->reg[0].base + (size_t)(rnd(w) % w->reg[0].np) * PG;
	long ret = 0, pid = getpid(), tid = syscall(SYS_gettid);
	static const char *names[] = { "getppid", "sched_yield", "page-fault", "nanosleep", "signal-handler-clobber", "fork", "syscall+fault+yield+sleep" };
	int is_child = 0;
	pid_t cpid = 0;

	for (k = 0; k < 64; k++) { u64 x = pat(w->seed ^ 0xABCD, (u32)w->g, k, v); memcpy(in + k * 8, &x, 8); }
	for (k = 0; k < 8; k++) xi[k] = 100.0 + (double)(rnd(w) % 1000) + (double)k / 8.0;
	/* a fresh zero page so the fault op really faults */
	if (v == 2 || v == 6) { u32 pi = (u32)((pg - w->reg[0].base) / PG); madvise(pg, PG, MADV_DONTNEED); w->reg[0].zero[pi] = 1; }
	hist(w, "regs: ymm0-15 + st0-7 + mxcsr=%x loaded, then %s", mx, names[v]);
	memset(out, 0xEE, sizeof out); memset(xo, 0xEE, sizeof xo);
	switch (v) {
	case 0: ret = regs_getppid(in, out, xi, xo, mx, &mxo, pg, 0, pid, tid); break;
	case 1: ret = regs_yield(in, out, xi, xo, mx, &mxo, pg, 0, pid, tid); break;
	case 2: ret = regs_fault(in, out, xi, xo, mx, &mxo, pg, 0, pid, tid); break;
	case 3: ret = regs_sleep(in, out, xi, xo, mx, &mxo, pg, &ts1, pid, tid); break;
	case 4: ret = regs_signal(in, out, xi, xo, mx, &mxo, pg, 0, pid, tid); break;
	case 5: ret = regs_fork(in, out, xi, xo, mx, &mxo, pg, 0, pid, tid); is_child = ret == 0; cpid = (pid_t)ret; break;
	default: ret = regs_mix(in, out, xi, xo, mx, &mxo, pg, &ts1, pid, tid); break;
	}
	__atomic_add_fetch(&S->regs_checks, 1, __ATOMIC_SEQ_CST);
	if (v == 2 || v == 6) w->reg[0].zero[(pg - w->reg[0].base) / PG] = 0;
	if (v == 2 || v == 6) { /* the fault op wrote 0x42/0x43 at word 0 of the page: the page is now unknown, rewrite it */
		fill_page(&w->reg[0], (u32)((pg - w->reg[0].base) / PG), ++w->g);
	}
	for (k = 0; k < 16; k++) {
		u64 e, a;

		memcpy(&e, in + k * 32, 8);
		memcpy(&a, out + k * 32, 8);
		if (memcmp(in + k * 32, out + k * 32, 32)) {
			unsigned q;

			for (q = 0; q < 4; q++) {
				memcpy(&e, in + k * 32 + q * 8, 8); memcpy(&a, out + k * 32 + q * 8, 8);
				if (e != a) break;
			}
			if (q == 4) q = 0;
			memcpy(&e, in + k * 32 + q * 8, 8); memcpy(&a, out + k * 32 + q * 8, 8);
			{
				char pb[96];

				snprintf(pb, sizeof pb, "REGISTER ymm%u qword %u (not memory)%s", k, q, is_child ? " [in fork CHILD]" : "");
				report(w, &out[k * 32 + q * 8], k * 4 + q, e, a, names[v], pb);
			}
			bad = 1;
		}
	}
	for (k = 0; k < 8; k++) {
		u64 e, a;

		memcpy(&e, &xi[k], 8); memcpy(&a, &xo[k], 8);
		if (e != a) { char pb[64]; snprintf(pb, sizeof pb, "REGISTER x87 st%u (not memory)%s", k, is_child ? " [in fork CHILD]" : ""); report(w, &xo[k], 100 + k, e, a, names[v], pb); bad = 1; }
	}
	if (mxo != mx) { u64 e = mx, a = mxo; report(w, &mxo, 200, e, a, names[v], "REGISTER mxcsr"); bad = 1; }
	if (is_child) child_fail_exit(w, bad);
	if (v == 5 && cpid > 0) { int st; waitpid(cpid, &st, 0); }
	(void)regs_ok;
}

/* ---- Wine-style context games ---- */
#include <asm/prctl.h>
static __thread volatile u64 ctx_probe;               /* TLS word: reached through this thread's FS base */
static __thread volatile int ctx_phase;               /* 1: the handler edits the context; 2: the SEGV handler restores the protection */
static __thread char *ctx_segv_page;
static u64 fsbase_of(void) { unsigned long v = 0; syscall(SYS_arch_prctl, ARCH_GET_FS, &v); return v; }
static u64 gsbase_of(void) { unsigned long v = 0; syscall(SYS_arch_prctl, ARCH_GET_GS, &v); return v; }
static int wine_segv(siginfo_t *si, ucontext_t *uc);
static void ctx_handler(int sig, siginfo_t *si, void *vuc)
{
	ucontext_t *uc = vuc;

	if (sig == SIGSEGV && wine_segv(si, uc)) return;
	if (sig == SIGSEGV && ctx_phase == 2) {
		mprotect(ctx_segv_page, PG, PROT_READ | PROT_WRITE);    /* fix and resume: the faulting store must re-execute */
		return;
	}
	if (sig == SIGSEGV) {                                 /* not the handled-fault test: a real, unexpected fault.  Say where, then die instead of re-faulting for ever */
		char m[200];
		int n = snprintf(m, sizeof m, "UNEXPECTED SIGSEGV pid %d addr %p rip %llx phase %d\n", getpid(), si->si_addr, (unsigned long long)uc->uc_mcontext.gregs[REG_RIP], ctx_phase);

		if (write(2, m, (size_t)n) < 0) { }
		signal(SIGSEGV, SIG_DFL);
		return;
	}
	if (ctx_phase != 1) return;
	uc->uc_mcontext.gregs[REG_R12] = (greg_t)0x1212121212121212ull;     /* edits: must be visible after sigreturn */
	uc->uc_mcontext.gregs[REG_R13] = (greg_t)0x1313131313131313ull;
	if (uc->uc_mcontext.fpregs) {
		uc->uc_mcontext.fpregs->_xmm[0].element[0] = 0x0a0a0a0a;
		uc->uc_mcontext.fpregs->mxcsr = 0x1f80;
	}
}
static void op_ctx(struct W *w)
{
	u32 v = (u32)(rnd(w) % 5);
	u64 fs0 = fsbase_of(), gs0 = gsbase_of(), tp = (u64)(unsigned long)&ctx_probe;

	ctx_probe = tp ^ w->seed;
	if (v == 0) {                                     /* ucontext edits across a tgkill(SIGUSR2) syscall */
		u64 r12 = 0, r13 = 0, keep14 = 0, keep15 = 0, x0out = 0;
		u64 pid = (u64)getpid(), tid = (u64)syscall(SYS_gettid);
		u64 seed14 = 0x1414141414141414ull, seed15 = 0x1515151515151515ull, r12in = pat(w->seed, (u32)w->g, 12, 1), x0in = 0xf0f0f0f0f0f0f0f0ull;

		hist(w, "ctx: SIGUSR2 handler edits r12/r13/xmm0; r14/r15/xmm0-high must survive");
		ctx_phase = 1;
		__asm__ volatile("mov %[r12i],%%r12\n\t" "mov %[s14],%%r14\n\t" "mov %[s15],%%r15\n\t" "movq %[x0i],%%xmm0\n\t" "mov $0x1313,%%r13\n\t"
				 "mov %[pid],%%rdi\n\t" "mov %[tid],%%rsi\n\t" "mov $12,%%edx\n\t" "mov $234,%%eax\n\t" "syscall\n\t"
				 "mov %%r12,%[r12o]\n\t" "mov %%r13,%[r13o]\n\t" "mov %%r14,%[k14]\n\t" "mov %%r15,%[k15]\n\t" "movq %%xmm0,%[x0o]\n\t"
				 : [r12o] "=m"(r12), [r13o] "=m"(r13), [k14] "=m"(keep14), [k15] "=m"(keep15), [x0o] "=m"(x0out)
				 : [r12i] "r"(r12in), [s14] "r"(seed14), [s15] "r"(seed15), [x0i] "m"(x0in), [pid] "m"(pid), [tid] "m"(tid)
				 : "rax", "rcx", "rdx", "rsi", "rdi", "r11", "r12", "r13", "r14", "r15", "xmm0", "memory");
		ctx_phase = 0;
		if (r12 != 0x1212121212121212ull) report(w, &r12, 12, 0x1212121212121212ull, r12, "ctx/handler-edit-r12-lost", "REGISTER r12 (handler edit not installed by sigreturn)");
		if (r13 != 0x1313131313131313ull) report(w, &r13, 13, 0x1313131313131313ull, r13, "ctx/handler-edit-r13-lost", "REGISTER r13");
		if (keep14 != seed14) report(w, &keep14, 14, seed14, keep14, "ctx/untouched-r14-lost", "REGISTER r14 (untouched by the handler)");
		if (keep15 != seed15) report(w, &keep15, 15, seed15, keep15, "ctx/untouched-r15-lost", "REGISTER r15 (untouched by the handler)");
		if ((x0out & 0xffffffffu) != 0x0a0a0a0au) report(w, &x0out, 0, 0x0a0a0a0aull, x0out & 0xffffffffu, "ctx/handler-edit-xmm0-lost", "REGISTER xmm0 low dword");
		if ((x0out >> 32) != (x0in >> 32)) report(w, &x0out, 0, x0in >> 32, x0out >> 32, "ctx/xmm0-high-dword-clobbered", "REGISTER xmm0 high dword (untouched by the handler)");
	} else if (v == 1) {                              /* SEGV on PROT_NONE, the handler restores RW and resumes: the store must re-execute */
		struct reg *r = &w->reg[rnd(w) % NREG];
		u32 pi = (u32)(rnd(w) % r->np), k;
		char *pg = r->base + (size_t)pi * PG;
		u64 want;
		volatile u64 *q = (volatile u64 *)pg;

		hist(w, "ctx: store to PROT_NONE page %u, SIGSEGV handler restores RW, the store re-executes", pi);
		fill_page(r, pi, ++w->g);
		want = 0xC0FFEE0000000000ull | w->g;
		mprotect(pg, PG, PROT_NONE);
		ctx_segv_page = pg; ctx_phase = 2;
		q[9] = want;
		ctx_phase = 0;
		if (q[9] != want) report(w, (void *)&q[9], 9, want, q[9], "ctx/segv-store-lost", "store after a SIGSEGV-handled fault");
		for (k = 0; k < WPP; k++) {
			if (k == 9) continue;
			if (q[k] != pat(r->seed, pi, k, r->gen[pi])) { report(w, (void *)&q[k], k, pat(r->seed, pi, k, r->gen[pi]), q[k], "ctx/segv-page-rest", "page changed around the handled fault"); break; }
		}
		fill_page(r, pi, ++w->g);
	} else {                                          /* FS/GS base and TLS across yield / fault / sleep / fork */
		hist(w, "ctx: FS=%llx GS=%llx TLS@%llx across yield/fault/sleep%s", (unsigned long long)fs0, (unsigned long long)gs0, (unsigned long long)tp, v == 4 ? "/fork" : "");
		sched_yield();
		{ volatile char *z = w->reg[0].base + (size_t)(rnd(w) % w->reg[0].np) * PG; (void)*z; }
		usleep(100);
		if (fsbase_of() != fs0) report(w, (void *)&ctx_probe, 0, fs0, fsbase_of(), "ctx/fsbase-changed", "FS base changed under a thread");
		if (gsbase_of() != gs0) report(w, (void *)&ctx_probe, 1, gs0, gsbase_of(), "ctx/gsbase-changed", "GS base changed under a thread");
		if (ctx_probe != (tp ^ w->seed)) report(w, (void *)&ctx_probe, 2, tp ^ w->seed, ctx_probe, "ctx/tls-word-lost", "TLS word read through FS lost its value");
		if (v == 4) {
			pid_t c = fork();

			if (c == 0) {
				int bad = fsbase_of() != fs0 || gsbase_of() != gs0 || ctx_probe != (tp ^ w->seed);

				if (bad) report(w, (void *)&ctx_probe, 3, fs0, fsbase_of(), "ctx/fork-child-fs-gs-tls", "FS/GS/TLS in fork child");
				child_fail_exit(w, bad);
			}
			if (c > 0) { int st; waitpid(c, &st, 0); if (!WIFEXITED(st) || WEXITSTATUS(st)) __atomic_add_fetch(&S->thread_fail, 1, __ATOMIC_SEQ_CST); }
		}
	}
}

/* ---- Wine-shaped patterns ----
 * 11 wprot    write watches / JIT: mprotect RO or PROT_NONE, take SIGSEGV, the handler restores RW and RETURNS (the faulting instruction re-executes); many threads; contents verified
 * 12 edit     the handler EDITS the ucontext: RIP skips the faulting store, rax/rcx/rdx/rsi/rdi/r9-r13 and xmm1 get chosen values; everything else (xmm0/2/3/4-7 hold 1.0, 2.0, ...) must survive
 * 13 suspend  Wine SuspendThread/SetThreadContext: A signals B, B's handler publishes its registers and futex-waits, A edits the context, B resumes with exactly A's registers
 * 14 signals  sigaltstack + nested signals (SA_NODEFER), signals interrupting futex/poll/read, with all registers checked around each syscall
 * 15 audio    memfd shared between two processes, eventfd-signalled producer/consumer ring (the winealsa/pulse path)
 */
#include <linux/futex.h>
#include <sys/eventfd.h>
#include <poll.h>
static long fut(int *uaddr, int op, int val, const struct timespec *ts) { return syscall(SYS_futex, uaddr, op | FUTEX_PRIVATE_FLAG, val, ts, NULL, 0); }

/* a register frame addressed ONLY through rbx by the asm below (rbx is neither edited by any handler nor part of the checked state) */
struct frame {
	u64 dec[12];            /*   0: rax rcx rdx rsi rdi r9 r10 r11 r12 r13 r14 r15 : decoy values loaded before the event */
	u64 pg;                 /*  96: r8 */
	u64 out[13];            /* 104: rax rcx rdx rsi rdi r8 r9 r10 r11 r12 r13 r14 r15 after the event */
	u64 xin[8];             /* 208: xmm0..3 (low, high) */
	u64 xin2[8];            /* 272: xmm4..7 */
	u64 xo[16];             /* 336: xmm0..7 after the event */
	u64 after;              /* 464 */
	u64 lo, hi;             /* 472, 480: the spin range (suspend) */
	int ready, stop;        /* 488, 492 */
	u64 args[5];            /* 496: syscall nr, rdi, rsi, rdx, r10 */
};
_Static_assert(__builtin_offsetof(struct frame, pg) == 96 && __builtin_offsetof(struct frame, out) == 104 && __builtin_offsetof(struct frame, xin) == 208 &&
	       __builtin_offsetof(struct frame, xin2) == 272 && __builtin_offsetof(struct frame, xo) == 336 && __builtin_offsetof(struct frame, after) == 464 &&
	       __builtin_offsetof(struct frame, ready) == 488 && __builtin_offsetof(struct frame, args) == 496, "frame layout is hard-coded in the asm");
#define LOAD_STATE \
	"movdqu 208(%%rbx),%%xmm0\n\t" "movdqu 224(%%rbx),%%xmm1\n\t" "movdqu 240(%%rbx),%%xmm2\n\t" "movdqu 256(%%rbx),%%xmm3\n\t" \
	"movdqu 272(%%rbx),%%xmm4\n\t" "movdqu 288(%%rbx),%%xmm5\n\t" "movdqu 304(%%rbx),%%xmm6\n\t" "movdqu 320(%%rbx),%%xmm7\n\t" \
	"mov 0(%%rbx),%%rax\n\t" "mov 8(%%rbx),%%rcx\n\t" "mov 16(%%rbx),%%rdx\n\t" "mov 24(%%rbx),%%rsi\n\t" "mov 32(%%rbx),%%rdi\n\t" "mov 40(%%rbx),%%r9\n\t" \
	"mov 48(%%rbx),%%r10\n\t" "mov 56(%%rbx),%%r11\n\t" "mov 64(%%rbx),%%r12\n\t" "mov 72(%%rbx),%%r13\n\t" "mov 80(%%rbx),%%r14\n\t" "mov 88(%%rbx),%%r15\n\t" \
	"mov 96(%%rbx),%%r8\n\t"
#define STORE_STATE \
	"mov %%rax,104(%%rbx)\n\t" "mov %%rcx,112(%%rbx)\n\t" "mov %%rdx,120(%%rbx)\n\t" "mov %%rsi,128(%%rbx)\n\t" "mov %%rdi,136(%%rbx)\n\t" "mov %%r8,144(%%rbx)\n\t" \
	"mov %%r9,152(%%rbx)\n\t" "mov %%r10,160(%%rbx)\n\t" "mov %%r11,168(%%rbx)\n\t" "mov %%r12,176(%%rbx)\n\t" "mov %%r13,184(%%rbx)\n\t" "mov %%r14,192(%%rbx)\n\t" "mov %%r15,200(%%rbx)\n\t" \
	"movdqu %%xmm0,336(%%rbx)\n\t" "movdqu %%xmm1,352(%%rbx)\n\t" "movdqu %%xmm2,368(%%rbx)\n\t" "movdqu %%xmm3,384(%%rbx)\n\t" \
	"movdqu %%xmm4,400(%%rbx)\n\t" "movdqu %%xmm5,416(%%rbx)\n\t" "movdqu %%xmm6,432(%%rbx)\n\t" "movdqu %%xmm7,448(%%rbx)\n\t"
#define FRAME_CLOBBERS "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "memory", "cc"

static const char *const regname[13] = { "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15" };
static const int decidx[13] = { 0, 1, 2, 3, 4, -1, 5, 6, 7, 8, 9, 10, 11 };           /* out[i] -> dec[] index (r8 = pg) */
static const u64 ED_VAL[13] = { 0xE1E1E1E1E1E1E1E1ull, 0xE2E2E2E2E2E2E2E2ull, 0xE3E3E3E3E3E3E3E3ull, 0xE4E4E4E4E4E4E4E4ull, 0xE5E5E5E5E5E5E5E5ull, 0,
				0xE9E9E9E9E9E9E9E9ull, 0xEAEAEAEAEAEAEAEAull, 0xEBEBEBEBEBEBEBEBull, 0xECECECECECECECECull, 0xEDEDEDEDEDEDEDEDull, 0, 0 };   /* r8, r14, r15 are never edited */
static const u64 ED_X1 = 0x4141414141414141ull;

static void frame_init(struct frame *F, u64 pg, u64 salt)
{
	static const u64 xi[8] = { 0x3ff0000000000000ull, 0, 0x3ff0000000000000ull, 0, 0x4000000000000000ull, 0, 0x3ff0000000000000ull, 0 };   /* xmm0=1.0 xmm1=1.0 xmm2=2.0 xmm3=1.0 */
	unsigned i;

	memset(F, 0, sizeof *F);
	for (i = 0; i < 12; i++) F->dec[i] = (0xA000000000000000ull | ((u64)(i + 1) * 0x0101010101010ull)) ^ (salt & 0x000fffffffffffffull);
	F->pg = pg;
	memcpy(F->xin, xi, sizeof xi);
	for (i = 0; i < 8; i++) F->xin2[i] = (0x5000000000000000ull | ((u64)(i + 1) * 0x0001010101010101ull)) ^ ((salt << 3) & 0x000fffffffffffffull);
}
/* edited: the registers the handler/A changed (ED_VAL) and xmm1's low qword (ED_X1).  syscall: rax=ret (not checked), rcx/r11 clobbered by the instruction, args in rdi rsi rdx r10 */
static int verify_frame(struct W *w, struct frame *F, int edited, int syscall_mode, const char *what)
{
	unsigned i, bad = 0;
	char pb[96];

	for (i = 0; i < 13; i++) {
		u64 e, a = F->out[i];

		if (syscall_mode && (i == 0 || i == 1 || i == 8)) continue;                          /* rax (return), rcx, r11 */
		e = decidx[i] < 0 ? F->pg : F->dec[decidx[i]];
		if (edited && ED_VAL[i]) e = ED_VAL[i];
		if (syscall_mode) { if (i == 4) e = F->args[1]; else if (i == 3) e = F->args[2]; else if (i == 2) e = F->args[3]; else if (i == 7) e = F->args[4]; }
		if (a != e) {
			snprintf(pb, sizeof pb, "REGISTER %s after %s%s", regname[i], what, a == 0x3ff0000000000000ull || a == 0x4000000000000000ull ? " (an XMM VALUE LEAKED INTO THIS GPR)" : "");
			report(w, &F->out[i], i, e, a, what, pb);
			bad = 1;
		}
	}
	for (i = 0; i < 8; i++) {                                                               /* xmm0..7 */
		u64 e_lo = i < 4 ? F->xin[2 * i] : F->xin2[2 * (i - 4)], e_hi = i < 4 ? F->xin[2 * i + 1] : F->xin2[2 * (i - 4) + 1];

		if (edited && i == 1) e_lo = ED_X1;
		if (F->xo[2 * i] != e_lo || F->xo[2 * i + 1] != e_hi) {
			snprintf(pb, sizeof pb, "REGISTER xmm%u after %s", i, what);
			report(w, &F->xo[2 * i], 100 + i, F->xo[2 * i] != e_lo ? e_lo : e_hi, F->xo[2 * i] != e_lo ? F->xo[2 * i] : F->xo[2 * i + 1], what, pb);
			bad = 1;
		}
	}
	return bad;
}

static __thread char *volatile wp_lo, *volatile wp_hi;                  /* a fault inside [wp_lo, wp_hi): restore RW on that page and RETURN */
static __thread volatile u64 wp_faults;
static __thread struct frame *edit_frame;
static __thread char *edit_lo, *edit_hi;
static __thread volatile u64 edit_hits;

static int wine_segv(siginfo_t *si, ucontext_t *uc)
{
	char *a = (char *)si->si_addr;

	if (wp_lo && a >= wp_lo && a < wp_hi) {
		mprotect((void *)((unsigned long)a & ~(PG - 1)), PG, PROT_READ | PROT_WRITE);
		wp_faults++;
		return 1;
	}
	if (Gbase && a >= Gbase && a < Gbase + (size_t)Gnp * PG) {          /* the shared region another thread write-protected */
		mprotect((void *)((unsigned long)a & ~(PG - 1)), PG, PROT_READ | PROT_WRITE);
		return 1;
	}
	if (edit_frame && a >= edit_lo && a < edit_hi) {      /* context edit: skip the faulting store, write chosen values */
		greg_t *g = uc->uc_mcontext.gregs;

		g[REG_RIP] = (greg_t)edit_frame->after;
		g[REG_RAX] = (greg_t)ED_VAL[0]; g[REG_RCX] = (greg_t)ED_VAL[1]; g[REG_RDX] = (greg_t)ED_VAL[2]; g[REG_RSI] = (greg_t)ED_VAL[3]; g[REG_RDI] = (greg_t)ED_VAL[4];
		g[REG_R9] = (greg_t)ED_VAL[6]; g[REG_R10] = (greg_t)ED_VAL[7]; g[REG_R11] = (greg_t)ED_VAL[8]; g[REG_R12] = (greg_t)ED_VAL[9]; g[REG_R13] = (greg_t)ED_VAL[10];
		if (uc->uc_mcontext.fpregs) memcpy(&uc->uc_mcontext.fpregs->_xmm[1], &ED_X1, 8);
#ifdef MI_SELFTEST_LEAK	/* detector self-test: the double 1.0 appears in rcx, the signature of an XMM value leaking into a GPR */
		g[REG_RCX] = (greg_t)0x3ff0000000000000ull;
#endif
		edit_hits++;
		return 1;
	}
	return 0;
}

static void op_wprot(struct W *w)
{
	struct reg *r = &w->reg[rnd(w) % NREG];
	u32 v = (u32)(rnd(w) % 5), lo, hi, i, n;
	char *a;
	static __thread unsigned char snap[8 * 4096];

	if (v == 3) {                                         /* JIT: write code, flip to RX, call, write-watch the code page, resume, patch, call again */
		unsigned char *code = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		int (*fn)(void);
		u32 k, imm1 = (u32)rnd(w) & 0xffffff, imm2 = (u32)rnd(w) & 0xffffff;

		if (code == MAP_FAILED) return;
		hist(w, "wprot/JIT: code page RW->RX call %x, write-watch fault, RW, patch, RX, call %x", imm1, imm2);
		code[0] = 0xb8; memcpy(code + 1, &imm1, 4); code[5] = 0xc3;
		for (k = 6; k < 64; k++) code[k] = 0xcc;
		mprotect(code, PG, PROT_READ | PROT_EXEC);
		fn = (int (*)(void))(void *)code;
		if ((u32)fn() != imm1) report(w, code, 0, imm1, (u32)fn(), "wprot/jit-first-call", "JIT code returned the wrong immediate");
		wp_lo = (char *)code; wp_hi = (char *)code + PG; wp_faults = 0;
		mprotect(code, PG, PROT_READ);                    /* write watch */
		memcpy(code + 1, &imm2, 4);                       /* SEGV -> handler RW -> the store re-executes */
		wp_lo = wp_hi = NULL;
		if (wp_faults < 1) report(w, code, 1, 1, wp_faults, "wprot/jit-write-watch-no-fault", "a write to a read-only code page did not fault");
		mprotect(code, PG, PROT_READ | PROT_EXEC);
		if ((u32)fn() != imm2) report(w, code, 2, imm2, (u32)fn(), "wprot/jit-patched-call", "patched JIT code returned the old immediate");
		munmap(code, PG);
		return;
	}
	if (v == 4) {                                         /* the process-wide region: PROT_NONE/RO while the other threads write their own words */
		u32 glo = (u32)(rnd(w) % Gnp), gn = 1 + (u32)(rnd(w) % 8);
		int prot = (rnd(w) & 1) ? PROT_NONE : PROT_READ;

		if (glo + gn > Gnp) gn = Gnp - glo;
		hist(w, "wprot/global: %s pages %u..%u of the shared region under the other writers", prot ? "PROT_READ" : "PROT_NONE", glo, glo + gn);
		mprotect(Gbase + (size_t)glo * PG, (size_t)gn * PG, prot);
		for (i = glo; i < glo + gn; i++) { g_write_own(w, i); g_verify_own(w, i, "wprot/global-own-after-fault"); }
		mprotect(Gbase + (size_t)glo * PG, (size_t)gn * PG, PROT_READ | PROT_WRITE);
		for (i = glo; i < glo + gn; i++) g_verify_own(w, i, "wprot/global-own-restored");
		return;
	}
	{
		u32 len = 1 + (u32)(rnd(w) % 8);

		if (len > r->np) len = r->np;
		lo = (u32)(rnd(w) % (r->np - len + 1)); hi = lo + len; n = hi - lo;
		a = r->base + (size_t)lo * PG;
	}
	for (i = lo; i < hi; i++) if (rnd(w) & 1) fill_page(r, i, ++w->g);
	verify_range(w, r, lo, hi, "wprot/pre");
	memcpy(snap, a, (size_t)n * PG);
	hist(w, "wprot: pages %u..%u %s, %s, handler restores RW and returns", lo, hi, v == 0 ? "PROT_READ" : "PROT_NONE", v == 2 ? "loads" : "stores");
	wp_lo = a; wp_hi = a + (size_t)n * PG; wp_faults = 0;
	mprotect(a, (size_t)n * PG, v == 0 ? PROT_READ : PROT_NONE);
	{
		u32 m = 1 + (u32)(rnd(w) % 24), q;

		for (q = 0; q < m; q++) {
			u32 pg = (u32)(rnd(w) % n), wd = (u32)(rnd(w) % WPP);
			volatile u64 *p = (volatile u64 *)(a + (size_t)pg * PG) + wd;

			if (v == 2) {
				u64 got = *p, exp;

				memcpy(&exp, snap + (size_t)pg * PG + wd * 8, 8);
				if (got != exp) report(w, (void *)p, wd, exp, got, "wprot/load-after-handled-fault", "value read after a handled PROT_NONE fault");
			} else {
				u64 val = mix(w->seed ^ ((u64)q << 20) ^ w->g ^ (u64)wd);

				*p = val;
				memcpy(snap + (size_t)pg * PG + wd * 8, &val, 8);
			}
		}
	}
	wp_lo = wp_hi = NULL;
	mprotect(a, (size_t)n * PG, PROT_READ | PROT_WRITE);          /* pages never touched are still protected until now */
	for (i = 0; i < n; i++) {
		volatile u64 *p = (volatile u64 *)(a + (size_t)i * PG);
		u32 k;

		for (k = 0; k < WPP; k++) {
			u64 exp;

			memcpy(&exp, snap + (size_t)i * PG + k * 8, 8);
			if (p[k] != exp) { report(w, (void *)&p[k], k, exp, p[k], "wprot/page-content-after-handled-faults", "page differs from the snapshot plus the stores made"); break; }
		}
	}
	for (i = lo; i < hi; i++) fill_page(r, i, ++w->g);    /* the stores broke the per-page pattern: re-establish it */
}

static void op_edit(struct W *w)
{
	struct reg *r = &w->reg[rnd(w) % NREG];
	u32 pi = (u32)(rnd(w) % r->np);
	char *pg = r->base + (size_t)pi * PG;
	struct frame F;
	unsigned char snap[PG];

	frame_init(&F, (u64)(unsigned long)pg + 8 * (rnd(w) % 64), w->seed);
	memcpy(snap, pg, PG);
	hist(w, "edit: store to PROT_NONE page %u; handler sets RIP past it and writes rax rcx rdx rsi rdi r9-r13 + xmm1; xmm0/2/3 hold 1.0/2.0/1.0", pi);
	edit_frame = &F; edit_lo = pg; edit_hi = pg + PG; edit_hits = 0;
	mprotect(pg, PG, PROT_NONE);
	__asm__ volatile(
		"lea 1f(%%rip),%%r8\n\t" "mov %%r8,464(%%rbx)\n\t"
		LOAD_STATE
		"movq %%r8,(%%r8)\n\t"                         /* faults; the handler moves RIP to 1: */
		"mov $0x6666,%%r8\n\t"                         /* reached only if the skip did not happen */
		"1:\n\t"
		STORE_STATE
		: : "b"(&F) : FRAME_CLOBBERS);
	edit_frame = NULL;
	mprotect(pg, PG, PROT_READ | PROT_WRITE);
	if (edit_hits != 1) report(w, pg, 0, 1, edit_hits, "edit/handler-runs", "the fault handler did not run exactly once");
	verify_frame(w, &F, 1, 0, "edit/ucontext");
	if (memcmp(snap, pg, PG)) report(w, pg, 1, 0, 1, "edit/skipped-store-executed", "the faulting store was supposed to be skipped but changed the page");
}

/* ---- (c) Wine-style thread suspend / SetThreadContext ---- */
struct susp {
	struct frame F;
	int published, resume;
	greg_t ctx[NGREG], newctx[NGREG];
	u64 xmm0, xmm1, newxmm1;
	pthread_t th;
};
static __thread struct susp *my_susp;
static void susp_handler(int sig, siginfo_t *si, void *vuc)
{
	ucontext_t *uc = vuc;
	struct susp *s = my_susp;
	int i;
	static const int regs[] = { REG_RAX, REG_RCX, REG_RDX, REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15, REG_RIP, REG_EFL };

	(void)sig; (void)si;
	if (!s) return;
	memcpy(s->ctx, uc->uc_mcontext.gregs, sizeof s->ctx);
	if (uc->uc_mcontext.fpregs) { memcpy(&s->xmm0, &uc->uc_mcontext.fpregs->_xmm[0], 8); memcpy(&s->xmm1, &uc->uc_mcontext.fpregs->_xmm[1], 8); }
	__atomic_store_n(&s->published, 1, __ATOMIC_SEQ_CST);
	fut(&s->published, FUTEX_WAKE, 1, NULL);
	while (!__atomic_load_n(&s->resume, __ATOMIC_SEQ_CST)) fut(&s->resume, FUTEX_WAIT, 0, NULL);
	for (i = 0; i < (int)(sizeof regs / sizeof regs[0]); i++) uc->uc_mcontext.gregs[regs[i]] = s->newctx[regs[i]];          /* SetThreadContext */
	if (uc->uc_mcontext.fpregs) memcpy(&uc->uc_mcontext.fpregs->_xmm[1], &s->newxmm1, 8);
}
static void *victim_fn(void *arg)
{
	struct susp *s = arg;
	static __thread char alt[32768];
	stack_t ss;

	memset(&ss, 0, sizeof ss); ss.ss_sp = alt; ss.ss_size = sizeof alt; sigaltstack(&ss, NULL);
	my_susp = s;
	__asm__ volatile(
		"lea 2f(%%rip),%%r8\n\t" "mov %%r8,472(%%rbx)\n\t" "lea 3f(%%rip),%%r8\n\t" "mov %%r8,480(%%rbx)\n\t" "mov %%r8,464(%%rbx)\n\t"
		LOAD_STATE
		"movl $1,488(%%rbx)\n\t"
		"2:\n\t" "cmpl $0,492(%%rbx)\n\t" "je 2b\n\t"
		"3:\n\t"
		STORE_STATE
		: : "b"(&s->F) : FRAME_CLOBBERS);
	return NULL;
}
static int wait_flag(int *p, int want, long ms)
{
	long waited = 0;

	while (__atomic_load_n(p, __ATOMIC_SEQ_CST) != want) {
		struct timespec ts = { 0, 2000000 };

		fut(p, FUTEX_WAIT, __atomic_load_n(p, __ATOMIC_SEQ_CST), &ts);
		waited += 2;
		if (waited > ms) return 0;
	}
	return 1;
}
static void op_suspend(struct W *w)
{
	struct susp *s = calloc(1, sizeof *s);
	int modify = (int)(rnd(w) & 1), i;
	static const int regs[] = { REG_RAX, REG_RCX, REG_RDX, REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15 };

	if (!s) return;
	frame_init(&s->F, 0x7777777777777777ull, w->seed);
	hist(w, "suspend: victim thread spins with known regs; SIGRTMIN, handler publishes + futex-waits, %s, resume", modify ? "A edits rax rcx rdx rsi rdi r9-r13 xmm1 and RIP (SetThreadContext)" : "A changes nothing");
	if (pthread_create(&s->th, NULL, victim_fn, s)) { free(s); return; }
	if (!wait_flag(&s->F.ready, 1, 5000)) { report(w, &s->F.ready, 0, 1, 0, "suspend/victim-never-ready", "victim thread did not start"); S->stop = 1; return; }
	pthread_kill(s->th, SIGRTMIN);
	if (!wait_flag(&s->published, 1, 5000)) { report(w, &s->published, 0, 1, 0, "suspend/handler-never-published", "the suspend signal was not delivered"); S->stop = 1; return; }
	for (i = 0; i < 13; i++) {                           /* what Wine's GetThreadContext would see: exactly the registers the victim loaded */
		u64 e = decidx[i] < 0 ? s->F.pg : s->F.dec[decidx[i]], a = (u64)s->ctx[regs[i]];

		if (a != e) { char pb[80]; snprintf(pb, sizeof pb, "PUBLISHED CONTEXT %s", regname[i]); report(w, &s->ctx[regs[i]], i, e, a, "suspend/published-context", pb); }
	}
	if (s->xmm0 != 0x3ff0000000000000ull) report(w, &s->xmm0, 100, 0x3ff0000000000000ull, s->xmm0, "suspend/published-xmm0", "PUBLISHED CONTEXT xmm0");
	if ((u64)s->ctx[REG_RIP] < s->F.lo || (u64)s->ctx[REG_RIP] >= s->F.hi) report(w, &s->ctx[REG_RIP], 101, s->F.lo, (u64)s->ctx[REG_RIP], "suspend/published-rip-outside-spin-loop", "PUBLISHED CONTEXT rip");
	memcpy(s->newctx, s->ctx, sizeof s->newctx);
	s->newxmm1 = s->xmm1;
	if (modify) {
		for (i = 0; i < 13; i++) if (ED_VAL[i]) s->newctx[regs[i]] = (greg_t)ED_VAL[i];
		s->newctx[REG_RIP] = (greg_t)s->F.after;
		s->newxmm1 = ED_X1;
	} else {
		__atomic_store_n(&s->F.stop, 1, __ATOMIC_SEQ_CST);                /* the spin loop ends by itself once the unchanged context is back */
	}
	__atomic_store_n(&s->resume, 1, __ATOMIC_SEQ_CST);
	fut(&s->resume, FUTEX_WAKE, 1, NULL);
	pthread_join(s->th, NULL);
	verify_frame(w, &s->F, modify, 0, modify ? "suspend/resumed-with-edited-context" : "suspend/resumed-unchanged");
	free(s);
}

/* ---- (d) nested signals on an altstack, signals interrupting blocking syscalls; every syscall runs with the full register frame checked ---- */
static __thread volatile int nest_depth, nest_runs, nest_max, nest_bad;
static __thread char *alt_lo, *alt_hi;
static __thread volatile int brk_runs;
static void nest_handler(int sig, siginfo_t *si, void *vuc)
{
	char probe;

	(void)sig; (void)si; (void)vuc;
	nest_runs++; nest_depth++;
	if (nest_depth > nest_max) nest_max = nest_depth;
	if (&probe < alt_lo || &probe >= alt_hi) nest_bad = 1;           /* a handler must run on the alternate stack */
	if (nest_depth < 3) syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), SIGRTMIN + 1);
	nest_depth--;
}
static void brk_handler(int sig, siginfo_t *si, void *vuc) { (void)sig; (void)si; (void)vuc; brk_runs++; }
static long frame_syscall(struct frame *F, u64 nr, u64 a, u64 b, u64 c, u64 d)
{
	F->args[0] = nr; F->args[1] = a; F->args[2] = b; F->args[3] = c; F->args[4] = d;
	__asm__ volatile(
		LOAD_STATE
		"mov 496(%%rbx),%%rax\n\t" "mov 504(%%rbx),%%rdi\n\t" "mov 512(%%rbx),%%rsi\n\t" "mov 520(%%rbx),%%rdx\n\t" "mov 528(%%rbx),%%r10\n\t"
		"syscall\n\t"
		STORE_STATE
		: : "b"(F) : FRAME_CLOBBERS);
	return (long)F->out[0];
}
struct helper { pthread_t target; int sig, mode, wfd, *word; };
static void *helper_fn(void *arg)
{
	struct helper *h = arg;
	u64 v = 0x1122334455667788ull;

	usleep(1500);
	pthread_kill(h->target, h->sig);
	usleep(1500);
	if (h->mode == 0) { __atomic_store_n(h->word, 1, __ATOMIC_SEQ_CST); fut(h->word, FUTEX_WAKE, 1, NULL); }
	else if (write(h->wfd, &v, 8) < 0) { }
	return NULL;
}
static void op_signals(struct W *w)
{
	struct frame F;
	u32 v = (u32)(rnd(w) % 4);

	if (!alt_lo) {                                   /* the range of THIS thread's real alternate stack (set up in worker()) */
		stack_t cur_ss;

		if (sigaltstack(NULL, &cur_ss) == 0 && cur_ss.ss_sp) { alt_lo = cur_ss.ss_sp; alt_hi = alt_lo + cur_ss.ss_size; }
	}
	if (v == 0) {                                    /* nested: three handler activations on the altstack, SA_NODEFER, registers intact around the tgkill */
		nest_runs = nest_max = nest_depth = nest_bad = 0;
		frame_init(&F, 0x7777777777777777ull, w->seed);
		hist(w, "signals: nested SIGRTMIN+1 x3 (SA_NODEFER, altstack) during tgkill, all registers checked");
		frame_syscall(&F, SYS_tgkill, (u64)getpid(), (u64)syscall(SYS_gettid), SIGRTMIN + 1, 0);
		if (nest_runs != 3 || nest_max != 3) report(w, (void *)&nest_runs, 0, 3, (u64)nest_runs, "signals/nested-count", "nested handler activations (runs, max depth)");
		if (nest_bad) report(w, (void *)&nest_bad, 0, 0, 1, "signals/not-on-altstack", "handler did not run on the alternate stack");
		verify_frame(w, &F, 0, 1, "signals/after-nested");
		return;
	} else {
		int fds[2], word = 0, ret = 0, tries = 0, sig = (int)(SIGRTMIN + 2 + (rnd(w) & 1));       /* +2 SA_RESTART, +3 not */
		struct helper h;
		pthread_t t;
		struct pollfd pfd;
		char buf[8] = { 0 };
		struct timespec ts = { 3, 0 };
		u64 got = 0;
		const char *nm = v == 1 ? "futex-wait" : (v == 2 ? "poll" : "read");

		if (pipe(fds)) return;
		brk_runs = 0;
		h.target = pthread_self(); h.sig = sig; h.mode = v == 1 ? 0 : 1; h.wfd = fds[1]; h.word = &word;
		hist(w, "signals: %s interrupted by %s, registers checked around every syscall", nm, sig == (int)SIGRTMIN + 2 ? "a SA_RESTART signal" : "a non-restarting signal");
		pfd.fd = fds[0]; pfd.events = POLLIN; pfd.revents = 0;
		pthread_create(&t, NULL, helper_fn, &h);
		for (tries = 0; tries < 8; tries++) {
			frame_init(&F, 0x7777777777777777ull, w->seed);
			if (v == 1) ret = (int)frame_syscall(&F, SYS_futex, (u64)(unsigned long)&word, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, (u64)(unsigned long)&ts);
			else if (v == 2) ret = (int)frame_syscall(&F, SYS_poll, (u64)(unsigned long)&pfd, 1, 3000, 0);
			else ret = (int)frame_syscall(&F, SYS_read, (u64)fds[0], (u64)(unsigned long)buf, 8, 0);
			verify_frame(w, &F, 0, 1, "signals/after-blocking-syscall");
			if (ret == -EINTR) continue;
			break;
		}
		pthread_join(t, NULL);
		memcpy(&got, buf, 8);
		if (v == 1 && !(ret == 0 || (ret == -EAGAIN && word == 1))) report(w, &ret, 1, 0, (u64)(long)ret, "signals/futex-result", "futex wait result after the interrupting signal and the wake");
		if (v == 2 && !(ret == 1 && (pfd.revents & POLLIN))) report(w, &ret, 2, 1, (u64)(long)ret, "signals/poll-result", "poll result after the interrupting signal and the write");
		if (v == 3 && !(ret == 8 && got == 0x1122334455667788ull)) report(w, &ret, 3, 8, (u64)(long)ret, "signals/read-result", "read result/data after the interrupting signal");
		if (brk_runs != 1) report(w, (void *)&brk_runs, 4, 1, (u64)brk_runs, "signals/handler-run-count", "the interrupting signal's handler did not run exactly once");
		close(fds[0]); close(fds[1]);
	}
}

/* ---- (e) the audio path: a memfd shared between two PROCESSES, eventfd-signalled producer and consumer ---- */
static void op_audio(struct W *w)
{
	enum { SLOTS = 8, ROUNDS = 120 };
	int fd = memfd_create("mi-audio", 0), data = eventfd(0, EFD_SEMAPHORE), space = eventfd(SLOTS, EFD_SEMAPHORE), inherited = (int)(rnd(w) & 1);
	char *map = NULL;
	u64 seed = w->seed ^ 0xA0D10ull, one = 1, n;
	u32 i, k;
	pid_t pid;
	int st = 0;

	if (fd < 0 || data < 0 || space < 0 || ftruncate(fd, (off_t)SLOTS * PG)) { if (fd >= 0) close(fd); if (data >= 0) close(data); if (space >= 0) close(space); return; }
	map = mmap(NULL, (size_t)SLOTS * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) { close(fd); close(data); close(space); return; }
	hist(w, "audio: memfd ring of %d pages shared with a forked consumer (%s mapping), eventfd data/space", SLOTS, inherited ? "inherited" : "child-created");
	__atomic_add_fetch(&S->forks, 1, __ATOMIC_SEQ_CST);
	pid = fork();
	if (pid < 0) { munmap(map, (size_t)SLOTS * PG); close(fd); close(data); close(space); return; }
	if (pid == 0) {                                      /* consumer: verify the producer's page, overwrite it with the reply pattern, release the slot */
		char *cm = inherited ? map : mmap(NULL, (size_t)SLOTS * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		int bad = cm == MAP_FAILED;

		for (i = 0; !bad && i < ROUNDS; i++) {
			volatile u64 *p = (volatile u64 *)(cm + (size_t)(i % SLOTS) * PG);

			if (read(data, &n, 8) != 8) { bad = 1; break; }
			for (k = 0; k < WPP; k++) if (p[k] != pat(seed, i, k, 1)) { report(w, (void *)&p[k], k, pat(seed, i, k, 1), p[k], "audio/consumer-sees-producer-page", "consumer read a stale/wrong word through its own mapping"); bad = 1; break; }
			for (k = 0; k < WPP; k++) p[k] = pat(seed, i, k, 2);
			if (write(space, &one, 8) != 8) { bad = 1; break; }
		}
		_exit(bad ? 1 : 0);
	}
	for (i = 0; i < ROUNDS; i++) {                       /* producer */
		volatile u64 *p = (volatile u64 *)(map + (size_t)(i % SLOTS) * PG);

		if (read(space, &n, 8) != 8) break;
		if (i >= SLOTS)
			for (k = 0; k < WPP; k++) if (p[k] != pat(seed, i - SLOTS, k, 2)) { report(w, (void *)&p[k], k, pat(seed, i - SLOTS, k, 2), p[k], "audio/producer-sees-consumer-reply", "producer read a stale/wrong word of the consumer's reply"); break; }
		for (k = 0; k < WPP; k++) p[k] = pat(seed, i, k, 1);
		if (write(data, &one, 8) != 8) break;
	}
	if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) { __atomic_add_fetch(&S->thread_fail, 1, __ATOMIC_SEQ_CST); fprintf(stderr, "AUDIO consumer abnormal status 0x%x\n", st); }
	for (i = ROUNDS - SLOTS; i < ROUNDS; i++) {         /* the last replies are still in the ring */
		volatile u64 *p = (volatile u64 *)(map + (size_t)(i % SLOTS) * PG);

		for (k = 0; k < WPP; k++) if (p[k] != pat(seed, i, k, 2)) { report(w, (void *)&p[k], k, pat(seed, i, k, 2), p[k], "audio/final-reply", "reply of the exited consumer not visible in the shared ring"); break; }
	}
	munmap(map, (size_t)SLOTS * PG); close(fd); close(data); close(space);
}

/* ---- threads ---- */
static void *hog(void *arg)
{
	int fd = open("/dev/zero", O_RDONLY);
	size_t sz = 32u << 20;
	char *b = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	(void)arg;
	if (fd < 0 || b == MAP_FAILED) return NULL;
	while (!S->stop && now_ns() < deadline_ns) {
		if (read(fd, b, sz) < 0) break;
		__atomic_add_fetch(&S->ops[9], 1, __ATOMIC_RELAXED);
	}
	return NULL;
}
static void thread_setup(struct W *w)
{
	static const u32 sizes[NREG] = { 16, 64, 256, 512 };
	unsigned i;
	struct shreg *s = &w->sh;

	for (i = 0; i < NREG; i++) {
		struct reg *r = &w->reg[i];

		r->np = sizes[i]; r->base = map_anon(r->np); r->seed = w->seed ^ ((u64)i << 56);
		if (!r->base) { fprintf(stderr, "mmap failed\n"); exit(2); }
		for (u32 k = 0; k < r->np; k++) { r->zero[k] = 1; if (rnd(w) & 1) fill_page(r, k, ++w->g); }
	}
	s->np = 32; s->seed = w->seed ^ 0x5151;
	s->fd = memfd_create("mi", 0);
	if (s->fd < 0 || ftruncate(s->fd, (off_t)s->np * PG)) { fprintf(stderr, "memfd failed\n"); exit(2); }
	s->a = mmap(NULL, s->np * PG, PROT_READ | PROT_WRITE, MAP_SHARED, s->fd, 0);
	s->b = mmap(NULL, s->np * PG, PROT_READ | PROT_WRITE, MAP_SHARED, s->fd, 0);
	s->p = mmap(NULL, s->np * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, s->fd, 0);
	if (s->a == MAP_FAILED || s->b == MAP_FAILED || s->p == MAP_FAILED) { fprintf(stderr, "memfd mmap failed\n"); exit(2); }
	for (i = 0; i < s->np; i++) if (rnd(w) & 1) sh_write_file(w, i, s->a);
	w->buf = malloc(8192);
}
static void *worker(void *arg)
{
	struct W *w = arg;
	int has_avx = __builtin_cpu_supports("avx");
	static const int weights[16] = { 22, 18, 8, 6, 6, 12, 5, 16, 14, 0, 10, 8, 6, 2, 4, 1 };
	int total = 0, i;

	cur = w;
	thread_setup(w);
	{ static __thread char alt[65536]; stack_t ss; struct sigaction c; memset(&ss, 0, sizeof ss); ss.ss_sp = alt; ss.ss_size = sizeof alt; sigaltstack(&ss, NULL); memset(&c, 0, sizeof c); c.sa_sigaction = ctx_handler; c.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER; sigaction(SIGSEGV, &c, NULL); sigaction(SIGUSR2, &c, NULL); }
	for (i = 0; i < 16; i++) if (opmask & (1ull << i)) total += weights[i];
	if (!total) return NULL;
	while (!S->stop && now_ns() < deadline_ns) {
		int sel = (int)(rnd(w) % (u64)total), op = 0;

		for (op = 0; op < 16; op++) { if (!(opmask & (1ull << op))) continue; if (sel < weights[op]) break; sel -= weights[op]; }
		if (op == 8 && !has_avx) continue;
		switch (op) {
		case 0: op_fill(w); break;
		case 1: op_prot(w); break;
		case 2: op_dontneed(w); break;
		case 3: op_munmap(w); break;
		case 4: op_mremap(w); break;
		case 5: op_shared(w); break;
		case 6: op_fork(w); break;
		case 7: op_global(w); break;
		case 10: op_ctx(w); break;
		case 11: op_wprot(w); break;
		case 12: op_edit(w); break;
		case 13: op_suspend(w); break;
		case 14: op_signals(w); break;
		case 15: op_audio(w); break;
		default: op_regs(w); break;
		}
		__atomic_add_fetch(&S->ops[op], 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

static int run_proc(int proc)
{
	pthread_t th[64], hg;
	struct W *ws = calloc((size_t)nthreads, sizeof(*ws));
	struct sigaction sa;
	int i;

	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = sigusr1; sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sigaction(SIGUSR1, &sa, NULL);
	{
		struct sigaction x;

		memset(&x, 0, sizeof x); x.sa_sigaction = susp_handler; x.sa_flags = SA_SIGINFO | SA_ONSTACK; sigaction(SIGRTMIN, &x, NULL);
		memset(&x, 0, sizeof x); x.sa_sigaction = nest_handler; x.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER; sigaction(SIGRTMIN + 1, &x, NULL);
		memset(&x, 0, sizeof x); x.sa_sigaction = brk_handler; x.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART; sigaction(SIGRTMIN + 2, &x, NULL);
		memset(&x, 0, sizeof x); x.sa_sigaction = brk_handler; x.sa_flags = SA_SIGINFO | SA_ONSTACK; sigaction(SIGRTMIN + 3, &x, NULL);
	}
	Gseed = mix(base_seed * 31 + (u64)proc);
	Gbase = mmap(NULL, (size_t)Gnp * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (Gbase == MAP_FAILED) return 2;
	for (i = 0; i < nthreads; i++) {
		ws[i].id = i; ws[i].proc = proc; ws[i].seed = mix(base_seed ^ ((u64)proc << 32) ^ (u64)i * 7919); ws[i].rng = ws[i].seed | 1;
		pthread_create(&th[i], NULL, worker, &ws[i]);
	}
	if (opmask & (1u << 9)) pthread_create(&hg, NULL, hog, NULL);
	for (i = 0; i < nthreads; i++) pthread_join(th[i], NULL);
	if (opmask & (1u << 9)) pthread_join(hg, NULL);
	return 0;
}

int main(int argc, char **argv)
{
	double secs = argc > 1 ? atof(argv[1]) : 60;
	int i, failed = 0;
	pid_t pids[16];

	if (argc > 2) nthreads = atoi(argv[2]);
	if (argc > 3) nprocs = atoi(argv[3]);
	if (argc > 4) opmask = strtoull(argv[4], NULL, 0);
	if (argc > 5) base_seed = strtoull(argv[5], NULL, 0);
	if (nthreads < 1 || nthreads > 60 || nprocs < 1 || nprocs > 16) { fprintf(stderr, "bad threads/procs\n"); return 2; }
	if (!__builtin_cpu_supports("avx")) fprintf(stderr, "mem_integrity: no AVX: regs op skipped\n");
	S = mmap(NULL, sizeof(*S), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (S == MAP_FAILED) return 2;
	deadline_ns = now_ns() + (u64)(secs * 1e9);
	for (i = 0; i < nprocs; i++) {
		pids[i] = fork();
		if (pids[i] == 0) _exit(run_proc(i));
	}
	for (i = 0; i < nprocs; i++) {
		int st = 0;

		if (waitpid(pids[i], &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) { fprintf(stderr, "worker process %d abnormal status 0x%x\n", i, st); failed = 1; }
	}
	printf("{\"test\":\"mem_integrity\",\"seconds\":%.0f,\"threads\":%d,\"procs\":%d,\"opmask\":\"0x%llx\",\"mismatches\":%llu,\"reports\":%llu,\"child_fail\":%llu,\"thread_fail\":%llu,\"forks\":%llu,"
	       "\"regs_checks\":%llu,\"ops\":[%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu]}\n",
	       secs, nthreads, nprocs, (unsigned long long)opmask, (unsigned long long)S->mismatches, (unsigned long long)S->reports, (unsigned long long)S->child_fail,
	       (unsigned long long)S->thread_fail, (unsigned long long)S->forks, (unsigned long long)S->regs_checks,
	       (unsigned long long)S->ops[0], (unsigned long long)S->ops[1], (unsigned long long)S->ops[2], (unsigned long long)S->ops[3], (unsigned long long)S->ops[4],
	       (unsigned long long)S->ops[5], (unsigned long long)S->ops[6], (unsigned long long)S->ops[7], (unsigned long long)S->ops[8], (unsigned long long)S->ops[9], (unsigned long long)S->ops[10], (unsigned long long)S->ops[11], (unsigned long long)S->ops[12], (unsigned long long)S->ops[13], (unsigned long long)S->ops[14], (unsigned long long)S->ops[15]);
	failed |= S->mismatches != 0 || S->child_fail != 0 || S->thread_fail != 0;
	puts(failed ? "mem_integrity: FAIL" : "mem_integrity: ok");
	return failed ? 1 : 0;
}
