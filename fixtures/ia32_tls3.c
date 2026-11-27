/* ia32_tls3.c: Linux's TLS descriptor ABI for an i386 process (x86-64 kernel, compat mode): THREE per-thread GDT TLS entries 12..14, set_thread_area(-1) takes the next free one,
 * get_thread_area, CLONE_SETTLS, fork copy, exec reset, any descriptor (byte-granular limits, 16-bit-safe fields), selectors loaded by plain `mov %ax,%fs|%gs`, 300 threads each holding
 * entries, Wine's own modify_ldt next to them (and the LDT read showing exactly the guest's entries).  Build: gcc -m32 -O1 -static -pthread (or dynamic); run on LKL and on any x86-64 Linux with
 * IA32 emulation (the reference).  usage: ia32_tls3 [all|alloc|desc|load|limit|clear|explicit|clone|fork|exec|signal|ldt|threads|threads-teb|selfexec]   exit 0 = every check passed.
 * NOT checked (documented deviation): `mov %gs,%ax` reads the native alias selector, not 0x6b -- a selector value copied to another thread (getcontext/setcontext across threads) names the
 * wrong base.  glibc i386 itself owns one TLS entry (its %gs, entry G): this program leaves G alone, tests the other two (E0, E1) and loads %fs (%gs only around raw asm that restores it);
 * the three-entry case with no libc is fixtures/ia32_tls3_raw.c. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <asm/ldt.h>
#include <ucontext.h>

static int failures, checks;
#define CHECK(c, ...) do { checks++; if (c) { printf("ok   "); } else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

static int sta(struct user_desc *d) { return (int)syscall(SYS_set_thread_area, d); }
static int gta(struct user_desc *d) { return (int)syscall(SYS_get_thread_area, d); }
static int mldt(int func, void *p, unsigned long n) { return (int)syscall(SYS_modify_ldt, func, p, n); }

static void udesc(struct user_desc *d, unsigned entry, const void *base, unsigned limit, int pages)
{
	memset(d, 0, sizeof(*d));
	d->entry_number = entry;
	d->base_addr = (uintptr_t)base;
	d->limit = limit;
	d->seg_32bit = 1;
	d->limit_in_pages = pages;
	d->useable = 1;
}
static unsigned sel_of(unsigned entry) { return entry * 8 + 3; }
static unsigned G, E0, E1;	/* glibc's own entry; the two other TLS entries (12..14 minus G) */
static void clr(unsigned e) { struct user_desc d; memset(&d, 0, sizeof(d)); d.entry_number = e; d.seg_not_present = 1; d.read_exec_only = 1; sta(&d); }

static inline void load_fs(unsigned sel) { __asm__ volatile("movw %w0,%%fs" : : "r"(sel) : "memory"); }
static inline unsigned fs0(void) { unsigned v; __asm__ volatile("movl %%fs:0,%0" : "=r"(v)); return v; }
static inline unsigned fsat(unsigned off) { unsigned v; __asm__ volatile("movl %%fs:(%1),%0" : "=r"(v) : "r"(off)); return v; }
/* load a TLS selector into %gs, read %gs:0, put glibc's own back (Linux's selector for its entry, G*8+3: `mov %gs,%ax` would read the NATIVE selector, see the header) -- no libc call in
 * between */
static unsigned gs_probe(unsigned sel)
{
	unsigned v;
	__asm__ volatile("movw %w1,%%gs\n\tmovl %%gs:0,%0\n\tmovw %w2,%%gs" : "=&r"(v) : "r"(sel), "r"(G * 8 + 3) : "memory");
	return v;
}

static unsigned marker[8] __attribute__((aligned(64))) = { 0xA0A0A001, 0xB0B0B002, 0xC0C0C003, 0xD0D0D004, 0xE0E0E005, 0xF0F0F006, 0x11110007, 0x22220008 };

static void t_alloc(void)
{
	struct user_desc d[4];
	unsigned i, got = 0, seen[16] = { 0 };

	for (i = 0; i < 3; i++) {
		udesc(&d[i], -1u, &marker[i], 0xfffff, 1);
		if (sta(&d[i]) != 0)
			break;
		got++;
		CHECK(d[i].entry_number >= 12 && d[i].entry_number <= 14 && d[i].entry_number != G, "set_thread_area(-1) #%u returns entry %u (12..14, not glibc's %u)", got, d[i].entry_number, G);
		seen[d[i].entry_number & 15]++;
	}
	CHECK(got == 2, "exactly two free entries next to glibc's (got %u)", got);
	CHECK(seen[E0 & 15] == 1 && seen[E1 & 15] == 1, "they are %u and %u, each once", E0, E1);
	udesc(&d[3], -1u, &marker[3], 0xfffff, 1); errno = 0;
	CHECK(sta(&d[3]) == -1 && errno == ESRCH, "the next set_thread_area(-1) fails ESRCH (errno %d)", errno);
	clr(E0); clr(E1);
}

static void t_desc(void)
{
	struct user_desc a, b; unsigned i, es[2] = { E0, E1 };

	for (i = 0; i < 2; i++) {
		udesc(&a, es[i], &marker[i], 0xfff + i, 0);	/* byte granular limit */
		a.useable = i & 1;
		CHECK(sta(&a) == 0, "explicit set_thread_area entry %u (byte-granular limit 0x%x)", es[i], a.limit);
		memset(&b, 0, sizeof(b)); b.entry_number = es[i];
		CHECK(gta(&b) == 0 && b.base_addr == a.base_addr && b.limit == a.limit && b.seg_32bit == 1 && b.limit_in_pages == 0 && b.useable == a.useable && b.contents == 0 &&
		      b.read_exec_only == 0 && b.seg_not_present == 0, "get_thread_area(%u) returns the descriptor set (base %p limit 0x%x useable %u)", es[i], (void *)b.base_addr, b.limit, b.useable);
	}
	memset(&b, 0, sizeof(b)); b.entry_number = 11; errno = 0;
	CHECK(gta(&b) == -1 && errno == EINVAL, "get_thread_area(11) EINVAL (errno %d)", errno);
	b.entry_number = 15; errno = 0;
	CHECK(gta(&b) == -1 && errno == EINVAL, "get_thread_area(15) EINVAL (errno %d)", errno);
	udesc(&a, 11, marker, 0xfffff, 1); errno = 0;
	CHECK(sta(&a) == -1 && errno == EINVAL, "set_thread_area(11) EINVAL (errno %d)", errno);
	a.entry_number = 15; errno = 0;
	CHECK(sta(&a) == -1 && errno == EINVAL, "set_thread_area(15) EINVAL (errno %d)", errno);
	/* arch/x86 tls_desc_okay(): only 32-bit data descriptors (contents 0 or 1), present; the empty and the all-zero forms clear the entry */
	udesc(&a, E0, marker, 0xfff, 0); a.seg_32bit = 0; errno = 0;
	CHECK(sta(&a) == -1 && errno == EINVAL, "a 16-bit descriptor is refused EINVAL (x86-64 Linux: espfix is LDT-only) (errno %d)", errno);
	udesc(&a, E0, marker, 0xfffff, 1); a.contents = 2; errno = 0;
	CHECK(sta(&a) == -1 && errno == EINVAL, "a code descriptor (contents 2) is refused EINVAL (errno %d)", errno);
	udesc(&a, E0, marker, 0xfffff, 1); a.contents = 1; errno = 0;
	CHECK(sta(&a) == 0, "an expand-down data descriptor (contents 1) is accepted (errno %d)", errno);
	udesc(&a, E0, marker, 0xfffff, 1); a.seg_not_present = 1; errno = 0;
	CHECK(sta(&a) == -1 && errno == EINVAL, "a non-empty not-present descriptor is refused EINVAL (errno %d)", errno);
	udesc(&a, E0, marker, 0xfffff, 1); a.read_exec_only = 1; errno = 0;
	CHECK(sta(&a) == 0, "a read-only data descriptor is accepted (errno %d)", errno);
	memset(&a, 0, sizeof(a)); a.entry_number = E0;
	CHECK(sta(&a) == 0, "the all-zero form clears the entry");
	memset(&b, 0xff, sizeof(b)); b.entry_number = E0;
	CHECK(gta(&b) == 0 && b.base_addr == 0 && b.limit == 0 && b.seg_not_present == 1, "  (reads back empty)");
	/* the empty form leaves the entry empty on read-back */
	clr(E0); memset(&b, 0xff, sizeof(b)); b.entry_number = E0;
	CHECK(gta(&b) == 0 && b.base_addr == 0 && b.limit == 0 && b.seg_32bit == 0 && b.seg_not_present == 1, "a cleared entry reads back empty (base %p, not_present %u)", (void *)b.base_addr, b.seg_not_present);
	clr(E1);
}

static void t_load(void)
{
	struct user_desc d[2]; unsigned i, es[2] = { E0, E1 };

	for (i = 0; i < 2; i++) {
		udesc(&d[i], es[i], &marker[i], 0xfffff, 1);
		CHECK(sta(&d[i]) == 0, "entry %u set", es[i]);
	}
	for (i = 0; i < 2; i++) {
		load_fs(sel_of(es[i]));
		CHECK(fs0() == marker[i], "%%fs = 0x%x reads marker %u (0x%x)", sel_of(es[i]), i, marker[i]);
		CHECK(gs_probe(sel_of(es[i])) == marker[i], "%%gs = 0x%x reads marker %u", sel_of(es[i]), i);
	}
	/* the selectors keep working across system calls and a context switch */
	load_fs(sel_of(E1));
	usleep(2000); sched_yield(); getpid();
	CHECK(fs0() == marker[1], "%%fs = 0x%x survives system calls and a yield", sel_of(E1));
	/* re-pointing an entry changes what a re-load sees */
	udesc(&d[1], E1, &marker[4], 0xfffff, 1);
	CHECK(sta(&d[1]) == 0, "entry %u re-pointed", E1);
	load_fs(sel_of(E1));
	CHECK(fs0() == marker[4], "a re-load of 0x%x sees the new base", sel_of(E1));
	load_fs(0);
	clr(E0); clr(E1);
}

static sigjmp_buf jb;
static void segv(int s, siginfo_t *si, void *u) { (void)s; (void)si; (void)u; siglongjmp(jb, 1); }

static void t_limit(void)
{
	struct user_desc d; struct sigaction sa, old; char *page = mmap(0, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	memset(page, 0x5a, 0x4000);
	*(unsigned *)(page + 0xffc) = 0x12345678;
	udesc(&d, E0, page, 0xfff, 0);	/* byte granular: Wine's TEB shape */
	CHECK(sta(&d) == 0, "set TEB-shaped descriptor (limit 0xfff, byte granular)");
	memset(&sa, 0, sizeof(sa)); sa.sa_sigaction = segv; sa.sa_flags = SA_SIGINFO | SA_NODEFER; sigaction(SIGSEGV, &sa, &old);
	load_fs(sel_of(E0));
	CHECK(fsat(0xffc) == 0x12345678, "the last dword inside the limit reads");
	if (!sigsetjmp(jb, 1)) { (void)fsat(0x1000); CHECK(0, "an access beyond the limit must fault"); }
	else CHECK(1, "an access beyond the limit faults (SIGSEGV)");
	load_fs(0);
	sigaction(SIGSEGV, &old, 0);
	clr(E0);
	munmap(page, 0x4000);
}

static void t_clear(void)
{
	struct user_desc d;

	udesc(&d, -1u, &marker[0], 0xfffff, 1); sta(&d); udesc(&d, -1u, &marker[1], 0xfffff, 1); sta(&d);
	clr(E1);	/* Linux's "clear" form */
	udesc(&d, -1u, &marker[5], 0xfffff, 1);
	CHECK(sta(&d) == 0 && d.entry_number == E1, "after clearing entry %u the next -1 reuses it (got %u)", E1, d.entry_number);
	clr(E0);
	udesc(&d, -1u, &marker[6], 0xfffff, 1);
	CHECK(sta(&d) == 0 && d.entry_number == E0, "and then %u (got %u)", E0, d.entry_number);
	clr(E0); clr(E1);
}

static void t_explicit(void)
{
	struct user_desc d;

	udesc(&d, E1, &marker[2], 0xfffff, 1);
	CHECK(sta(&d) == 0, "explicit entry %u on an empty set", E1);
	udesc(&d, -1u, &marker[0], 0xfffff, 1);
	CHECK(sta(&d) == 0 && d.entry_number == E0, "then -1 gives %u (got %u)", E0, d.entry_number);
	udesc(&d, E0, &marker[1], 0xfffff, 1);
	CHECK(sta(&d) == 0, "an explicit overwrite of a used entry is allowed");
	load_fs(sel_of(E1));
	CHECK(fs0() == marker[2], "entry %u loads", E1);
	load_fs(0);
	clr(E0); clr(E1);
}

static unsigned wine_v;	/* the %fs value the main thread read: Wine keeps it process-wide (gdt_fs_sel) and every new thread passes its index to set_thread_area */
static volatile unsigned wine_thr_val, wine_thr_rc, wine_thr_idx_ok;
static void *thr_winefs(void *arg)
{
	struct user_desc d;
	unsigned v;

	udesc(&d, wine_v >> 3, arg, 0xfff, 0);		/* this thread's own TEB */
	wine_thr_rc = (unsigned)sta(&d);
	__asm__ volatile("movw %w0,%%fs" : : "r"(wine_v) : "memory");
	v = fs0();
	wine_thr_val = v;
	syscall(SYS_getpid);
	wine_thr_idx_ok = fs0() == v;
	return NULL;
}

/* stock Wine's TEB setup (dlls/ntdll/unix/signal_i386.c): the preloader's descriptor is in %fs; ntdll READS %fs, passes its index to set_thread_area with the TEB's descriptor (limit 0xfff,
 * byte granular), then reloads %fs with the value it read.  Linux: %fs is 0x63 + 8k; here the read returns the native stand-in and the kernel maps its index to the slot. */
static void t_winefs(void)
{
	struct user_desc d;
	unsigned e, v, idx;

	udesc(&d, -1u, &marker[0], 0xfffff, 1);
	CHECK(sta(&d) == 0, "preloader-style set_thread_area(-1)");
	e = d.entry_number;
	load_fs(sel_of(e));
	CHECK(fs0() == marker[0], "preloader's %%fs loads");
	{ unsigned short w; __asm__ volatile("movw %%fs,%0" : "=r"(w)); v = w; }
	idx = v >> 3;
	udesc(&d, idx, &marker[3], 0xfff, 0);
	CHECK(sta(&d) == 0, "set_thread_area(index of the %%fs it read) with the TEB descriptor");
	__asm__ volatile("movw %w0,%%fs" : : "r"(v) : "memory");
	CHECK(fs0() == marker[3], "reloading the read %%fs value gives the TEB base at once");
	syscall(SYS_getpid);
	CHECK(fs0() == marker[3], "and after a kernel entry");
	wine_v = v;
	{
		pthread_t t;
		pthread_create(&t, NULL, thr_winefs, &marker[5]);
		pthread_join(t, NULL);
		CHECK(wine_thr_rc == 0 && wine_thr_val == marker[5] && wine_thr_idx_ok, "a new thread: set_thread_area(the index main read) + reload gives ITS TEB (rc %d, %#x)", (int)wine_thr_rc, wine_thr_val);
		CHECK(fs0() == marker[3], "and the main thread's TEB is unchanged");
	}
	load_fs(0);
	load_fs(sel_of(e));
	CHECK(fs0() == marker[3], "loading Linux's selector of the entry gives the TEB base");
	memset(&d, 0, sizeof(d)); d.entry_number = e;
	CHECK(gta(&d) == 0 && d.base_addr == (uintptr_t)&marker[3] && d.limit == 0xfff && !d.limit_in_pages, "get_thread_area shows the TEB descriptor");
	load_fs(0);
	clr(e);
	udesc(&d, 2, &marker[0], 0xfffff, 1);
	CHECK(sta(&d) == -1 && errno == EINVAL, "entry 2 with no TLS selector in a register is still EINVAL (errno %d)", errno);
}

/* the GE-Proton flow: Wine reads %fs, a restored context then reloads %fs with 0 (`mov %esi,%fs`), and only then set_thread_area(read value >> 3) with the TEB runs; Linux does not look at %fs */
static void t_winefs_zeroed(void)
{
	struct user_desc d;
	unsigned e, v, idx; unsigned short w;

	udesc(&d, -1u, &marker[0], 0xfffff, 1);
	CHECK(sta(&d) == 0, "preloader-style set_thread_area(-1)");
	e = d.entry_number;
	load_fs(sel_of(e));
	__asm__ volatile("movw %%fs,%0" : "=r"(w));
	v = w; idx = v >> 3;
	load_fs(0);
	udesc(&d, idx, &marker[4], 0xfff, 0);
	CHECK(sta(&d) == 0, "set_thread_area(index of the %%fs it read) after %%fs was reloaded with 0");
	__asm__ volatile("movw %w0,%%fs" : : "r"(v) : "memory");
	CHECK(fs0() == marker[4], "reloading the read %%fs value gives the TEB base");
	syscall(SYS_getpid);
	CHECK(fs0() == marker[4], "and after a kernel entry");
	load_fs(0);
	clr(e);
}

static volatile unsigned child_seen[3];
static void *thr_tls(void *arg)
{
	struct user_desc d, inh;
	memset(&inh, 0, sizeof(inh)); inh.entry_number = E0;
	child_seen[2] = gta(&inh) == 0 && inh.base_addr == (uintptr_t)&marker[0];	/* a new thread starts with a copy of its creator's TLS array */
	udesc(&d, -1u, &marker[(uintptr_t)arg & 7], 0xfffff, 1);
	int r = sta(&d);
	child_seen[0] = (unsigned)r | (d.entry_number << 8);
	load_fs(sel_of(d.entry_number)); child_seen[1] = fs0(); load_fs(0);
	return 0;
}

static void t_clone(void)
{
	struct user_desc d; pthread_t t;

	/* the creating thread holds E0: a new thread starts with a COPY of its creator's TLS array (arch/x86 copy_thread), so it sees E0 and its own -1 takes the other free entry */
	udesc(&d, -1u, &marker[0], 0xfffff, 1); sta(&d);
	pthread_create(&t, 0, thr_tls, (void *)(uintptr_t)5); pthread_join(t, 0);
	CHECK(child_seen[2] == 1, "the new thread inherited its creator's entry %u", E0);
	CHECK((child_seen[0] & 0xff) == 0 && (child_seen[0] >> 8) == E1, "its own set_thread_area takes the remaining free entry (%u)", child_seen[0] >> 8);
	CHECK(child_seen[1] == marker[5], "  and loads its own base (%x)", child_seen[1]);
	clr(E0); clr(E1);
}

/* raw clone with CLONE_SETTLS and a user_desc: the child (no libc) runs on its own stack and reads %gs:0 -- the descriptor installed for it */
static volatile unsigned raw_child_val;
static int raw_child(void *arg) { (void)arg; unsigned v; __asm__ volatile("movl %%gs:0,%0" : "=r"(v)); raw_child_val = v; return 0; }
static void t_rawclone(void)
{
	struct user_desc d; char *stack = mmap(0, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
	pid_t p;

	udesc(&d, E1, &marker[3], 0xfffff, 1);
	p = clone(raw_child, stack + 65536, CLONE_VM | CLONE_SETTLS | SIGCHLD, 0, 0, &d);
	CHECK(p > 0, "clone(CLONE_SETTLS) with a user_desc (entry %u) succeeds (errno %d)", E1, errno);
	if (p > 0) { int st; waitpid(p, &st, 0); CHECK(WIFEXITED(st), "  the child ran"); }
	munmap(stack, 65536);
}

static void t_fork(void)
{
	struct user_desc d, e; pid_t p; int st;

	udesc(&d, E0, &marker[0], 0xfffff, 1); sta(&d);
	p = fork();
	if (!p) {
		memset(&e, 0, sizeof(e)); e.entry_number = E0;
		int ok = gta(&e) == 0 && e.base_addr == (uintptr_t)&marker[0];
		load_fs(sel_of(E0)); ok = ok && fs0() == marker[0]; load_fs(0);
		udesc(&d, -1u, &marker[7], 0xfffff, 1); ok = ok && sta(&d) == 0 && d.entry_number == E1;	/* E1 is free in the child's copy */
		_exit(ok ? 0 : 1);
	}
	waitpid(p, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "a forked child inherits entry %u and finds %u free (status 0x%x)", E0, E1, st);
	memset(&e, 0, sizeof(e)); e.entry_number = E1;
	CHECK(gta(&e) == 0 && e.base_addr == 0, "the parent's entry %u is untouched by the child", E1);
	clr(E0); clr(E1);
}

static void t_exec(char *self)
{
	struct user_desc d; pid_t p; int st;

	udesc(&d, E0, &marker[0], 0xfffff, 1); sta(&d);
	p = fork();
	if (!p) { execl(self, self, "selfexec", (char *)0); _exit(99); }
	waitpid(p, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "exec resets the TLS entries (status 0x%x)", st);
	clr(E0);
}
/* in the exec'ed image glibc has set up its own entry again: every OTHER entry is empty and -1 gives the lowest free one */
static int selfexec(void)
{
	struct user_desc d, e; unsigned g = 0, i, owned = 0;

	for (i = 12; i <= 14; i++) {
		memset(&e, 0, sizeof(e)); e.entry_number = i;
		if (gta(&e) != 0) return 1;
		if (e.base_addr != 0) { g = i; owned++; }
		else if (e.limit != 0 || e.seg_32bit != 0) return 1;
	}
	if (owned != 1) return 3;	/* after exec only glibc's own entry exists */
	udesc(&d, -1u, marker, 0xfffff, 1);
	return sta(&d) == 0 && d.entry_number == (g == 12 ? 13 : 12) ? 0 : 2;
}

static volatile unsigned sig_gs_in_handler, sig_val_in_handler, sig_fs_in_handler;
static void usr1(int s, siginfo_t *si, void *u)
{
	ucontext_t *uc = u; (void)s; (void)si;
	sig_fs_in_handler = uc->uc_mcontext.gregs[REG_FS] & 0xffff;
	sig_val_in_handler = fs0();	/* the kernel leaves the interrupted %fs in place for the handler: Linux loads the user's own segment registers */
}
static void t_signal(void)
{
	struct user_desc d; struct sigaction sa;

	udesc(&d, E1, &marker[1], 0xfffff, 1); sta(&d);
	memset(&sa, 0, sizeof(sa)); sa.sa_sigaction = usr1; sa.sa_flags = SA_SIGINFO; sigaction(SIGUSR1, &sa, 0);
	load_fs(sel_of(E1));
	raise(SIGUSR1);
	CHECK(sig_fs_in_handler == sel_of(E1), "the signal frame shows %%fs = 0x%x (got 0x%x)", sel_of(E1), sig_fs_in_handler);
	CHECK(sig_val_in_handler == marker[1], "the handler runs with the thread's %%fs (reads 0x%x)", sig_val_in_handler);
	CHECK(fs0() == marker[1], "sigreturn restores %%fs");
	load_fs(0);
	clr(E1);
}

static void t_ldt(void)
{
	struct user_desc d, e; unsigned char *buf; int n; unsigned i;

	/* a process that never wrote its LDT reads 0 bytes, TLS entries or not (arch/x86 read_ldt: no LDT yet) */
	buf = malloc(65536);
	udesc(&d, E0, &marker[0], 0xfffff, 1); sta(&d);
	n = mldt(0, buf, 65536);
	CHECK(n == 0, "modify_ldt read returns 0 bytes while the guest has written no LDT entry, though a TLS entry is set (%d)", n);
	free(buf);
	/* Wine-style guest LDT use next to the TLS entries */
	for (i = 0; i < 2; i++) {
		udesc(&e, 5 + i * 20, &marker[3 + i], 0xfffff, 1);
		e.entry_number = 5 + i * 20;
		CHECK(mldt(0x11, &e, sizeof(e)) == 0, "modify_ldt write entry %u", e.entry_number);
	}
	buf = malloc(65536);
	memset(buf, 0xee, 65536);
	n = mldt(0, buf, 65536);
	CHECK(n == 65536, "modify_ldt read pretends to read the whole 64 KiB (zero-filled past the table) (%d)", n);
	{
		unsigned bad = 0, present = 0;

		for (i = 0; i < 8192; i++) {
			uint64_t v; memcpy(&v, buf + i * 8, 8);
			if (i == 5 || i == 25) { if (v) present++; }
			else if (v) bad++;
		}
		CHECK(present == 2, "the guest's two entries (5, 25) are in the table");
		CHECK(bad == 0, "no other entry is visible: no alias, no cs32 entry, nothing the guest did not write (%u)", bad);
	}
	free(buf);
	load_fs(5 * 8 + 7);
	CHECK(fs0() == marker[3], "a guest LDT selector 0x2f loads its entry");
	load_fs(sel_of(E0));
	CHECK(fs0() == marker[0], "and TLS selector 0x%x still loads, alongside it", sel_of(E0));
	load_fs(25 * 8 + 7);
	CHECK(fs0() == marker[4], "guest LDT entry 25 (0xcf) loads");
	load_fs(0);
	for (i = 0; i < 2; i++) { memset(&e, 0, sizeof(e)); e.entry_number = 5 + i * 20; e.seg_not_present = 1; e.read_exec_only = 1; mldt(0x11, &e, sizeof(e)); }
	clr(E0);
}

/* modify_ldt entries beyond 64: Wine's 16-bit / DPMI paths allocate many (Linux allows 8192; here everything below the core's own 32-bit code entry, the TLS aliases taking the top) */
static void t_ldtwide(void)
{
	struct user_desc e; unsigned char *buf = malloc(65536); unsigned i, bad = 0, seen = 0;
	int n;

	for (i = 64; i < 256; i++) {
		udesc(&e, i, &marker[i & 7], 0xfffff, 1);
		if (mldt(0x11, &e, sizeof(e)) != 0) bad++;
	}
	CHECK(bad == 0, "modify_ldt writes entries 64..255 (%u refused)", bad);
	n = mldt(0, buf, 65536);
	CHECK(n == 65536, "modify_ldt read after the wide writes (%d)", n);
	for (i = 0; i < 8192; i++) {
		uint64_t v; memcpy(&v, buf + i * 8, 8);
		if (i >= 64 && i < 256) { if (v) seen++; } else if (i >= 256 && v) bad++;	/* (entries below 64 may be left by earlier tests) */
	}
	CHECK(seen == 192 && bad == 0, "exactly the 192 written entries are visible, nothing above them (%u seen, %u stray)", seen, bad);
	load_fs(64 * 8 + 7);  CHECK(fs0() == marker[0], "entry 64 loads");
	load_fs(100 * 8 + 7); CHECK(fs0() == marker[4], "entry 100 loads");
	load_fs(255 * 8 + 7); CHECK(fs0() == marker[7], "entry 255 loads");
	load_fs(0);
	for (i = 64; i < 256; i++) { memset(&e, 0, sizeof(e)); e.entry_number = i; e.seg_not_present = 1; e.read_exec_only = 1; mldt(0x11, &e, sizeof(e)); }
	free(buf);
}

/* LKL only (ia32.sh): the TLS aliases come from the top of a 512-entry native table, the guest's entries from the bottom; a guest write that would reach an alias is refused (-ENOMEM) */
#define NALIAS 8
static pthread_barrier_t abar;
static void *thr_alias(void *arg)
{
	struct user_desc d; unsigned *mem = malloc(64);

	(void)arg;
	udesc(&d, -1u, mem, 0xfff, 0);
	if (sta(&d)) mem = NULL;
	pthread_barrier_wait(&abar);
	pthread_barrier_wait(&abar);
	return mem ? NULL : (void *)1;
}
static void t_ldtalias(void)
{
	struct user_desc e; pthread_t t[NALIAS]; unsigned i; int rc;
	void *r; unsigned lost = 0;

	udesc(&e, 511, &marker[0], 0xfffff, 1);
	if (mldt(0x11, &e, sizeof(e)) == 0) { printf("skip ldtalias: a table with more than 512 entries\n"); return; }
	pthread_barrier_init(&abar, NULL, NALIAS + 1);
	for (i = 0; i < NALIAS; i++) pthread_create(&t[i], NULL, thr_alias, NULL);
	pthread_barrier_wait(&abar);
	udesc(&e, 506, &marker[1], 0xfffff, 1);
	errno = 0; rc = mldt(0x11, &e, sizeof(e));
	CHECK(rc == -1 && errno == ENOMEM, "with %d aliased threads alive a guest write at entry 506 (an alias lives there) is refused ENOMEM (rc %d errno %d)", NALIAS, rc, errno);
	udesc(&e, 500, &marker[2], 0xfffff, 1);
	CHECK(mldt(0x11, &e, sizeof(e)) == 0, "a guest write at entry 500, below every alias, works");
	load_fs(500 * 8 + 7); CHECK(fs0() == marker[2], "and loads");
	load_fs(0);
	pthread_barrier_wait(&abar);
	for (i = 0; i < NALIAS; i++) { pthread_join(t[i], &r); lost += r != NULL; }
	CHECK(lost == 0, "every thread got its alias (%u failed)", lost);
	udesc(&e, 506, &marker[1], 0xfffff, 1);
	CHECK(mldt(0x11, &e, sizeof(e)) == 0, "after the threads exit their aliases are free: entry 506 can be written");
	for (i = 0; i < 2; i++) { memset(&e, 0, sizeof(e)); e.entry_number = i ? 506 : 500; e.seg_not_present = 1; e.read_exec_only = 1; mldt(0x11, &e, sizeof(e)); }
}

#define NTHR 300
static int nonflat;	/* the second descriptor is Wine's TEB shape (limit 0xfff, byte granular): LDT-alias backed on LKL, one pool entry per thread */
static pthread_barrier_t bar;
static volatile int thr_bad, thr_ldt_bad;
static void *thr_many(void *arg)
{
	uintptr_t id = (uintptr_t)arg; struct user_desc a, b; unsigned *mem = malloc(64); unsigned *mem2 = malloc(64);

	mem[0] = 0x7000 + id; mem2[0] = 0x9000 + id;
	udesc(&a, -1u, mem, 0xfffff, 1); if (nonflat) udesc(&b, -1u, mem2, 0xfff, 0); else udesc(&b, -1u, mem2, 0xfffff, 1);
	if (sta(&a) || sta(&b) || a.entry_number == b.entry_number) { __atomic_add_fetch(&thr_bad, 1, __ATOMIC_RELAXED); pthread_barrier_wait(&bar); pthread_barrier_wait(&bar); return 0; }
	if (id % 7 == 0) {	/* Wine-style: a guest LDT selector of its own next to the two TLS entries */
		struct user_desc l; udesc(&l, 32 + (id / 7) % 30, mem, 0xfffff, 1); l.entry_number = 32 + (id / 7) % 30;	/* from 32 up, as Wine's ldt_alloc_entry */
		if (mldt(0x11, &l, sizeof(l))) __atomic_add_fetch(&thr_ldt_bad, 1, __ATOMIC_RELAXED);
	}
	pthread_barrier_wait(&bar);	/* every thread holds its entries at the same time */
	load_fs(sel_of(a.entry_number));
	if (fs0() != 0x7000 + id) __atomic_add_fetch(&thr_bad, 1, __ATOMIC_RELAXED);
	load_fs(sel_of(b.entry_number));
	if (fs0() != 0x9000 + id) __atomic_add_fetch(&thr_bad, 1, __ATOMIC_RELAXED);
	if (gs_probe(sel_of(a.entry_number)) != 0x7000 + id) __atomic_add_fetch(&thr_bad, 1, __ATOMIC_RELAXED);
	load_fs(0);
	pthread_barrier_wait(&bar);
	return 0;
}
static void t_threads(void)
{
	thr_bad = thr_ldt_bad = 0;
	pthread_t t[NTHR]; unsigned i, created = 0; pthread_attr_t at;

	pthread_attr_init(&at); pthread_attr_setstacksize(&at, 128 * 1024);
	pthread_barrier_init(&bar, 0, NTHR + 1);
	for (i = 0; i < NTHR; i++) if (!pthread_create(&t[i], &at, thr_many, (void *)(uintptr_t)i)) created++;
	CHECK(created == NTHR, "%u of %d threads created", created, NTHR);
	if (created != NTHR) { printf("ia32_tls3 FAIL (%d checks)\n", checks); fflush(stdout); _exit(1); }	/* the threads wait for each other at a barrier */
	pthread_barrier_wait(&bar);
	pthread_barrier_wait(&bar);
	for (i = 0; i < created; i++) pthread_join(t[i], 0);
	CHECK(thr_bad == 0, "300 threads each held two TLS entries at once (%s) and read their own bases (%d bad)", nonflat ? "the second a byte-granular TEB-shaped one" : "flat", thr_bad);
	CHECK(thr_ldt_bad == 0, "Wine-style modify_ldt entries written alongside (%d refused)", thr_ldt_bad);
}

int main(int argc, char **argv)
{
	const char *w = argc > 1 ? argv[1] : "all";
	int all = !strcmp(w, "all");

	if (!strcmp(w, "selfexec")) return selfexec();
	{
		unsigned i, n = 0, owned = 0;

		for (i = 12; i <= 14; i++) {	/* glibc's own entry is the one that is set (mov %gs,%ax would show the native selector, see the header) */
			struct user_desc e; memset(&e, 0, sizeof(e)); e.entry_number = i;
			if (gta(&e) == 0 && e.base_addr != 0) { G = i; owned++; continue; }
			if (n == 0) E0 = i; else if (n == 1) E1 = i;
			n++;
		}
		if (owned != 1 || n != 2) { printf("expected exactly one TLS entry in use (glibc's %%gs), found %u: run this program as an i386 process\n", owned); return 2; }
		printf("glibc owns entry %u; testing %u and %u\n", G, E0, E1);
	}
	if (all || !strcmp(w, "alloc")) t_alloc();
	if (all || !strcmp(w, "desc")) t_desc();
	if (all || !strcmp(w, "load")) t_load();
	if (all || !strcmp(w, "limit")) t_limit();
	if (all || !strcmp(w, "clear")) t_clear();
	if (all || !strcmp(w, "explicit")) t_explicit();
	if (all || !strcmp(w, "winefs")) { t_winefs(); t_winefs_zeroed(); }
	if (all || !strcmp(w, "clone")) { t_clone(); t_rawclone(); }
	if (all || !strcmp(w, "fork")) t_fork();
	if (all || !strcmp(w, "exec")) t_exec(argv[0]);
	if (all || !strcmp(w, "signal")) t_signal();
	if (all || !strcmp(w, "ldt")) t_ldt();
	if (all || !strcmp(w, "threads")) t_threads();
	if (all || !strcmp(w, "threads-teb")) { nonflat = 1; t_threads(); }
	if (all || !strcmp(w, "ldtwide")) t_ldtwide();
	if (!strcmp(w, "ldtalias")) t_ldtalias();
	printf("ia32_tls3 %s (%d checks)\n", failures ? "FAIL" : "ok", checks);
	return failures != 0;
}
