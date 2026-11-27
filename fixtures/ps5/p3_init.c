/*
 * p3_init.c - PID 1 of the first PS5 LKL guest (P3).  Freestanding static x86-64 Linux ELF: no libc, no dynamic
 * linking, raw `syscall`.  Build (tools/ps5-p3-rootfs.py does it):
 *   gcc -O1 -static -nostdlib -ffreestanding -fno-stack-protector -fno-builtin -mgeneral-regs-only \
 *       -fno-asynchronous-unwind-tables -fcf-protection=none -Wl,--build-id=none -Wl,-z,noexecstack \
 *       -Wl,-z,noseparate-code -s -o p3_init p3_init.c
 *
 * Every step is one line `P3: <step> ok` or `P3: <step> FAIL(<code>)`, written to /dev/kmsg (kernel log ring) and
 * to fd 2 (/dev/console is opened and installed as fd 0/1/2 first when fd 2 is not open).  <code> is a positive
 * Linux errno, or one of our own codes >= 1000 (1001 data mismatch, 1002 clock went backwards, 1003 wrong child
 * status, 1004 readback mismatch, 2000+n getpid() returned n).  A failing step never stops the run: PID 1 does not
 * exit before `P3: DONE`; then reboot(POWER_OFF) (exit_signal 0 = the core's orderly halt).  If reboot() returns
 * an error, the line `P3: reboot FAIL(errno)` follows and, in the guest, PID 1 sleeps for ever (never exits); with
 * the environment variable P3_HOST=1 (host test) it exits 0 instead.  P3_TMPDIR=<dir> relocates step (g)'s file
 * (default /tmp).
 */

typedef unsigned long u64;
typedef long s64;
typedef unsigned int u32;
typedef unsigned char u8;

#define NR_read 0
#define NR_write 1
#define NR_close 3
#define NR_mmap 9
#define NR_mprotect 10
#define NR_munmap 11
#define NR_dup3 292
#define NR_nanosleep 35
#define NR_getpid 39
#define NR_clone 56
#define NR_wait4 61
#define NR_fcntl 72
#define NR_reboot 169
#define NR_mknodat 259
#define NR_clock_gettime 228
#define NR_exit_group 231
#define NR_openat 257
#define NR_unlinkat 263

static inline s64 sc(s64 n, s64 a, s64 b, s64 c, s64 d, s64 e, s64 f)
{
	register s64 r10 __asm__("r10") = d;
	register s64 r8 __asm__("r8") = e;
	register s64 r9 __asm__("r9") = f;
	s64 ret;

	__asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
	return ret;
}
#define SC1(n, a) sc(n, (s64)(a), 0, 0, 0, 0, 0)
#define SC2(n, a, b) sc(n, (s64)(a), (s64)(b), 0, 0, 0, 0)
#define SC3(n, a, b, c) sc(n, (s64)(a), (s64)(b), (s64)(c), 0, 0, 0)
#define SC4(n, a, b, c, d) sc(n, (s64)(a), (s64)(b), (s64)(c), (s64)(d), 0, 0)
#define SC6(n, a, b, c, d, e, f) sc(n, (s64)(a), (s64)(b), (s64)(c), (s64)(d), (s64)(e), (s64)(f))

#define AT_FDCWD (-100)
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR 2
#define O_CREAT 0100
#define O_TRUNC 01000
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_PRIVATE 2
#define MAP_ANONYMOUS 0x20
#define SIGCHLD 17
#define CLOCK_MONOTONIC 1
#define F_GETFD 1
#define ENOENT 2

static int kfd = -1;      /* /dev/kmsg */
static int host_mode;     /* P3_HOST=1: exit instead of sleeping when reboot() fails */
static const char *tmpdir = "/tmp";

static u64 slen(const char *s)
{
	u64 n = 0;

	while (s[n])
		n++;
	return n;
}

static int open_path(const char *p, int flags, int mode)
{
	return (int)SC4(NR_openat, AT_FDCWD, p, flags, mode);
}

static void open_log(void)
{
	long r;

	if (SC2(NR_fcntl, 2, F_GETFD) < 0) {                       /* fd 2 not open: use the console */
		int c = open_path("/dev/console", O_RDWR, 0);

		if (c < 0 && c == -ENOENT) {
			SC4(NR_mknodat, AT_FDCWD, "/dev/console", 020600, (5 << 8) | 1);   /* char 5:1 */
			c = open_path("/dev/console", O_RDWR, 0);
		}
		if (c >= 0) {
			if (c != 0)
				SC3(NR_dup3, c, 0, 0);
			if (c != 1)
				SC3(NR_dup3, c, 1, 0);
			if (c != 2)
				SC3(NR_dup3, c, 2, 0);
			if (c > 2)
				SC1(NR_close, c);
		}
	}
	r = open_path("/dev/kmsg", O_WRONLY, 0);
	if (r < 0 && r == -ENOENT) {
		SC4(NR_mknodat, AT_FDCWD, "/dev/kmsg", 020600, (1 << 8) | 11);       /* char 1:11 */
		r = open_path("/dev/kmsg", O_WRONLY, 0);
	}
	kfd = r < 0 ? -1 : (int)r;
}

/* One log line: `<6>` kmsg priority prefix for kmsg only, then the text and a newline. */
static void emit(const char *text)
{
	char buf[128];
	u64 n = slen(text), i;

	if (n > sizeof(buf) - 5)
		n = sizeof(buf) - 5;
	buf[0] = '<'; buf[1] = '6'; buf[2] = '>';
	for (i = 0; i < n; i++)
		buf[3 + i] = text[i];
	buf[3 + n] = '\n';
	if (kfd >= 0)
		SC3(NR_write, kfd, buf, n + 4);
	SC3(NR_write, 2, buf + 3, n + 1);
}

/* "P3: <step> ok" / "P3: <step> FAIL(<code>)" */
static void report(const char *step, long code)
{
	char b[96];
	u64 n = 0, i;
	char d[24];
	int nd = 0;
	static const char head[] = "P3: ";

	for (i = 0; i < 4; i++)
		b[n++] = head[i];
	for (i = 0; step[i] && n < 60; i++)
		b[n++] = step[i];
	if (code == 0) {
		b[n++] = ' '; b[n++] = 'o'; b[n++] = 'k';
	} else {
		static const char f[] = " FAIL(";

		for (i = 0; i < 6; i++)
			b[n++] = f[i];
		if (code < 0) {
			b[n++] = '-';
			code = -code;
		}
		while (code) {
			d[nd++] = (char)('0' + code % 10);
			code /= 10;
		}
		while (nd)
			b[n++] = d[--nd];
		b[n++] = ')';
	}
	b[n] = 0;
	emit(b);
}

/* steps return 0 (ok), a positive errno or a code >= 1000 */
static long errn(s64 r)
{
	return r < 0 ? -r : 0;
}

static long step_getpid(void)
{
	s64 p = SC1(NR_getpid, 0);

	if (p < 0)
		return -p;
	return p == 1 ? 0 : 2000 + p;
}

#define REGION (64 * 1024)
#define PAGE 4096
#define WORDS (PAGE / 8)
static volatile u64 *region;

static u64 pat(u64 page, u64 i)
{
	return 0x5033000000000000ul ^ (page << 20) ^ (i * 0x9e3779b1ul);
}

static long step_mmap(void)
{
	s64 r = SC6(NR_mmap, 0, REGION, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	u64 pg, i;

	if (r < 0 && r > -4096)
		return -r;
	region = (volatile u64 *)r;
	for (pg = 0; pg < REGION / PAGE; pg++)               /* fresh anonymous memory reads as zero (first touch = read fault) */
		if (region[pg * WORDS] != 0)
			return 1001;
	for (pg = 0; pg < REGION / PAGE; pg++)               /* write every page */
		for (i = 0; i < WORDS; i++)
			region[pg * WORDS + i] = pat(pg, i);
	for (pg = 0; pg < REGION / PAGE; pg++)               /* read back */
		for (i = 0; i < WORDS; i++)
			if (region[pg * WORDS + i] != pat(pg, i))
				return 1001;
	return 0;
}

static long step_mprotect(void)
{
	char *base = (char *)region;
	s64 r;
	u64 i;

	if (!region)
		return 14;                                   /* EFAULT: the mmap step failed, nothing to protect */
	r = SC3(NR_mprotect, base + 16384, 16384, PROT_READ);
	if (r < 0)
		return -r;
	for (i = 0; i < WORDS; i++)                          /* still readable, content intact (page 4 = first page of the range) */
		if (region[4 * WORDS + i] != pat(4, i))
			return 1001;
	r = SC3(NR_mprotect, base + 16384, 16384, PROT_READ | PROT_WRITE);
	if (r < 0)
		return -r;
	for (i = 0; i < WORDS; i++)                          /* writable again */
		region[4 * WORDS + i] = ~pat(4, i);
	for (i = 0; i < WORDS; i++)
		if (region[4 * WORDS + i] != ~pat(4, i))
			return 1004;
	return 0;
}

static long step_munmap(void)
{
	if (!region)
		return 14;
	return errn(SC2(NR_munmap, region, REGION));
}

struct ts { s64 sec, nsec; };

static long step_clock(void)
{
	struct ts a, b;
	s64 r = SC2(NR_clock_gettime, CLOCK_MONOTONIC, &a);

	if (r < 0)
		return -r;
	r = SC2(NR_clock_gettime, CLOCK_MONOTONIC, &b);
	if (r < 0)
		return -r;
	if (b.sec < a.sec || (b.sec == a.sec && b.nsec < a.nsec))
		return 1002;
	return 0;
}

static long step_fork(void)
{
	s64 pid = SC6(NR_clone, SIGCHLD, 0, 0, 0, 0, 0);    /* fork semantics */
	int st = 0;
	s64 r;

	if (pid < 0)
		return -pid;
	if (pid == 0) {
		for (;;)
			SC1(NR_exit_group, 7);
	}
	r = SC4(NR_wait4, pid, &st, 0, 0);
	if (r < 0)
		return -r;
	if (r != pid || (st & 0x7f) != 0 || ((st >> 8) & 0xff) != 7)
		return 1003;
	return 0;
}

static long step_tmpfile(void)
{
	static const char text[] = "p3 line 1\np3 line 2\np3 line 3\n";
	char path[160], got[sizeof(text)];
	u64 n = 0, i, dl = slen(tmpdir);
	static const char leaf[] = "/p3_init.txt";
	s64 fd, r;

	if (dl > 120)
		return 36;                                   /* ENAMETOOLONG */
	for (i = 0; i < dl; i++)
		path[n++] = tmpdir[i];
	for (i = 0; i < sizeof(leaf); i++)
		path[n++] = leaf[i];
	fd = open_path(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -fd;
	r = SC3(NR_write, fd, text, sizeof(text) - 1);
	SC1(NR_close, fd);
	if (r < 0)
		return -r;
	if (r != (s64)sizeof(text) - 1)
		return 5;                                    /* EIO: short write */
	fd = open_path(path, O_RDONLY, 0);
	if (fd < 0)
		return -fd;
	for (i = 0; i < sizeof(got); i++)
		got[i] = 0;
	r = SC3(NR_read, fd, got, sizeof(got) - 1);
	SC1(NR_close, fd);
	SC3(NR_unlinkat, AT_FDCWD, path, 0);
	if (r < 0)
		return -r;
	if (r != (s64)sizeof(text) - 1)
		return 1004;
	for (i = 0; i < sizeof(text) - 1; i++)
		if (got[i] != text[i])
			return 1004;
	return 0;
}

static const char *getenv_(char **envp, const char *name)
{
	for (; *envp; envp++) {
		const char *e = *envp, *n = name;

		while (*n && *e == *n) {
			e++;
			n++;
		}
		if (!*n && *e == '=')
			return e + 1;
	}
	return 0;
}

__attribute__((noreturn)) void c_main(u64 *sp)
{
	long argc = (long)sp[0];
	char **envp = (char **)(sp + 1 + argc + 1);
	const char *v;
	struct ts nap = { 3600, 0 };

	v = getenv_(envp, "P3_TMPDIR");
	if (v && v[0] == '/')
		tmpdir = v;
	v = getenv_(envp, "P3_HOST");
	host_mode = v && v[0] == '1';

	open_log();
	emit("P3: BEGIN");
	report("getpid", step_getpid());
	report("mmap", step_mmap());
	report("mprotect", step_mprotect());
	report("munmap", step_munmap());
	report("clock", step_clock());
	report("fork", step_fork());
	report("tmpfile", step_tmpfile());
	emit("P3: DONE");
	{
		s64 r = SC4(NR_reboot, 0xfee1dead, 672274793, 0x4321fedc, 0);   /* MAGIC1, MAGIC2, LINUX_REBOOT_CMD_POWER_OFF */

		report("reboot", errn(r) ? errn(r) : 1005);
	}
	if (host_mode)
		SC1(NR_exit_group, 0);
	for (;;)                                             /* PID 1 never exits on its own */
		SC2(NR_nanosleep, &nap, 0);
}

__asm__(".text\n.globl _start\n_start:\n"
	"	xor %ebp, %ebp\n"
	"	mov %rsp, %rdi\n"
	"	and $-16, %rsp\n"
	"	call c_main\n"
	"	hlt\n");
