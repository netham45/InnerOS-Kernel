/*
 * PID 1 of the test kernel of tests/virtgpu_idle_uml_host.py.  Programs with memory and mapped files they use all the time, and others with memory they never touch again.
 *  1. What a game may take is all but the memory in use, and new memory counts as in use.
 *  2. A game takes all of that; the programs in use go on, and what they wrote is intact.
 *  3. When a program stops using its memory the game may take it seconds later; when it ends, at once.
 *  4. A game that reads files at RATE while it takes its buffers gets the memory they were read into.
 *  5. The normal zone: with how little room left there the kernel survives growing by GROWTH.
 *  6. Whose pages go: a desktop comes back to each of its pages and to each page of its code every SLOW seconds, another program never does.  Buffers that need less
 *     than that one has take it from that one, although the desktop's memory cgroup is as large and its code could be dropped without writing it anywhere.
 *  7. What went to swap comes back 64 KiB per read, in whatever order it is used.
 *  8. Programs use more memory than there is, all the time.  One that wakes every 10 ms never waits for the disk, and a small one with a realtime thread loses nothing,
 *     although it does not touch its memory at all.
 * In a boot of its own ("files"), with zram as Bazzite has it:
 *  9. What Borderlands 4 did on the console: memory is full of GPU buffers, program memory and zram, and the game comes back to its files after seconds.  They stay, and
 *     memory nobody used for longer goes.
 */
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/swap.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096ul
#define MIB (1l << 20)
#define USED 240l	/* MiB of program memory in use */
#define NEW 120l	/* ... and of one that just starts */
#define CODE 40l	/* ... and of a mapped file */
#define COLD 320l	/* never touched again */
#define RATE 150l	/* MiB/s of files read once, as a level loads */
#define ROOM 128l	/* VGTT_KERNEL_GROWTH: a full game's last pages are here, where the kernel has to grow */
#define SLOW 8		/* seconds */
#define SLACK 40l	/* a sample of 4096 pages, and the programs of the test itself */
/*
 * What the kernel grows by after a game has taken everything, in MiB: from 300 on the desktop to the measured peak of 350, and 300 more threads of 128 KiB, whose
 * stacks come out of the same zone.
 */
#define GROWTH 88

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); printf(" (errno %d)\n", errno); } } while (0)

struct state { long idle, desktop, spare, gpu, kernel, reserve; int oom; };
static volatile struct { long rounds, worst_ms, bad, read; int rest; } *sh;

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static struct state state(void)
{
	struct state s = { 0 };
	FILE *f = fopen("/proc/gpu", "r");

	if (!f || fscanf(f, "%ld %ld %ld %ld %ld %ld %d", &s.idle, &s.desktop, &s.spare, &s.gpu, &s.kernel, &s.reserve, &s.oom) != 7)
		CHECK(0, "/proc/gpu");
	fclose(f);
	return s;
}

static int command(const char *fmt, long n)
{
	char buf[32];
	int fd = open("/proc/gpu", O_WRONLY), len = snprintf(buf, sizeof(buf), fmt, n), ok;

	ok = write(fd, buf, len) == len;
	close(fd);
	return ok ? 0 : -1;
}

static long meminfo(const char *key)
{
	static char buf[8192];
	int fd = open("/proc/meminfo", O_RDONLY);
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	char *p;

	close(fd);
	buf[n > 0 ? n : 0] = 0;
	p = strstr(buf, key);
	return p ? atol(p + strlen(key)) / 1024 : -1;
}

static void show(const char *what)
{
	struct state s = state();

	printf("RESULT %-28s game=%ld desktop=%ld normal_spare=%ld gpu=%ld free=%ld anon=%ld file=%ld reserve=%ld\n", what, s.idle, s.desktop, s.spare, s.gpu, meminfo("MemFree:"),
	       meminfo("AnonPages:"), meminfo("Cached:") + meminfo("Buffers:"), s.reserve);
}

/* Uses @mib of memory and CODE of a file twice a second, until sh->rest; what it reads is what it wrote. */
static pid_t program(long mib, int uses)
{
	int p[2];
	char c;
	pid_t pid;

	CHECK(pipe(p) == 0, "pipe");
	pid = fork();
	if (pid == 0) {
		uint64_t *m = mmap(NULL, mib * MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		int fd = open("/dev/ubdb", O_RDONLY);
		volatile char *code = mmap(NULL, CODE * MIB, PROT_READ, MAP_SHARED, fd, 0);

		for (long i = 0; i < mib * 256; i++)
			m[i * 512] = i ^ mib;
		if (code == MAP_FAILED || write(p[1], "x", 1) != 1)
			_exit(1);
		for (;;) {
			double t = now();

			if (uses && !sh->rest) {
				for (long i = 0; i < mib * 256; i++)
					sh->bad += m[i * 512] != (uint64_t)(i ^ mib);
				for (long i = 0; i < CODE * 256; i++)
					(void)code[i * PAGE];
				sh->rounds++;
				if ((now() - t) * 1000 > sh->worst_ms)
					sh->worst_ms = (now() - t) * 1000;
			}
			usleep(500000);
		}
	}
	CHECK(read(p[0], &c, 1) == 1, "a program did not start");
	close(p[0]);
	close(p[1]);
	return pid;
}

/* Reads a file that is larger than memory, each page once. */
static pid_t stream(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		static char buf[MIB];
		int fd = open("/dev/ubdc", O_RDONLY);
		double start = now();

		for (long mib = 0; read(fd, buf, MIB) == MIB; ) {
			double ahead = start + ++mib / (double)RATE - now();

			if (ahead > 0)
				usleep(ahead * 1e6);
			sh->read = mib;
		}
		pause();
	}
	return pid;
}

static void end(pid_t pid)
{
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
}

static void put(const char *file, const char *fmt, long n)
{
	char buf[32];
	int fd = open(file, O_WRONLY), len = snprintf(buf, sizeof(buf), fmt, n);

	CHECK(fd >= 0 && write(fd, buf, len) == len, "%s", file);
	close(fd);
}

/* The nth number after @key in @file. */
static long number(const char *file, const char *key, int nth)
{
	static char buf[32768];
	int fd = open(file, O_RDONLY);
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	char *p;
	long v = -1;

	CHECK(n > 0, "%s", file);
	close(fd);
	buf[n > 0 ? n : 0] = 0;
	p = strstr(buf, key);
	for (p = p ? p + strlen(key) : NULL; p && nth >= 0; nth--)
		v = strtol(p, &p, 10);
	return v;
}

static long swapped_mib(pid_t pid)
{
	char file[32];

	snprintf(file, sizeof(file), "/proc/%d/status", pid);
	return number(file, "VmSwap:", 0) / 1024;
}

/*
 * MIB of memory in the memory cgroup @group.  Every page of it, and of a mapped file, is used each @every seconds, a bit of it all the time; 0: no file, and when it gets
 * a signal all pages in no order.
 */
static volatile sig_atomic_t go;
static void on_go(int sig) { (void)sig; go = 1; }

static pid_t grouped(const char *group, long mib, int every)
{
	char procs[64];
	int p[2];
	char c;
	pid_t pid;

	CHECK(mkdir(group, 0755) == 0 && pipe(p) == 0, "%s", group);
	pid = fork();
	if (pid == 0) {
		const long pages = mib * 256, part = every ? pages / (every * 20) + 1 : 0;
		uint64_t *m;

		signal(SIGUSR1, on_go);
		snprintf(procs, sizeof(procs), "%s/cgroup.procs", group);
		put(procs, "%ld", getpid());
		m = mmap(NULL, mib * MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		for (long i = 0; i < pages; i++)
			m[i * 512] = i ^ mib;
		if (write(p[1], "x", 1) != 1)
			_exit(1);
		if (every) {
			volatile char *code = mmap(NULL, CODE * MIB, PROT_READ, MAP_SHARED, open("/dev/ubdb", O_RDONLY), 0);

			for (long at = 0; ; usleep(50000))
				for (long n = 0; n < part; n++, at = (at + 1) % pages) {
					sh->bad += m[at * 512] != (uint64_t)(at ^ mib);
					(void)code[at * (CODE * 256) / pages * PAGE];
				}
		}
		while (!go)
			usleep(10000);
		for (long i = 0, at = 0; i < pages; i++, at = (at + 40503) % pages)		/* a prime: every page once */
			sh->bad += m[at * 512] != (uint64_t)(at ^ mib);
		sh->read = -1;
		pause();
	}
	CHECK(read(p[0], &c, 1) == 1, "a program did not start");
	close(p[0]);
	close(p[1]);
	return pid;
}

static void choice(void)
{
	pid_t desktop, other;
	long took, reads, pages, file;

	other = grouped("/cg/other", COLD, 0);
	desktop = grouped("/cg/desktop", COLD, SLOW);
	sleep(4 * SLOW);

	file = number("/sys/block/ubdb/stat", "", 2);
	/* in two parts: the first look at any page finds it used */
	took = meminfo("MemFree:") + COLD / 4;
	CHECK(command("take %ld", took) == 0, "no room");
	sleep(SLOW / 2);
	CHECK(command("take %ld", COLD / 4) == 0, "no room");
	sleep(SLOW * 3 / 2);
	file = (number("/sys/block/ubdb/stat", "", 2) - file) / 2048;
	printf("RESULT whose pages went: the desktop's %ld MiB, the other program's %ld MiB, of %ld each; of the desktop's code %ld MiB were read again\n", swapped_mib(desktop),
	       swapped_mib(other), COLD, file);
	CHECK(file <= CODE / 10, "%ld", file);
	CHECK(swapped_mib(other) >= COLD / 2, "%ld", swapped_mib(other));
	CHECK(swapped_mib(desktop) <= COLD / 20, "%ld", swapped_mib(desktop));
	command("free", 0);
	end(desktop);

	reads = number("/sys/block/ubda/stat", "", 0);
	pages = number("/proc/vmstat", "\npswpin ", 0);
	sh->read = 0;
	kill(other, SIGUSR1);
	while (sh->read != -1)
		usleep(10000);
	reads = number("/sys/block/ubda/stat", "", 0) - reads;
	pages = number("/proc/vmstat", "\npswpin ", 0) - pages;
	printf("RESULT back from swap in no order: pages=%ld reads=%ld\n", pages, reads);
	CHECK(pages >= COLD * 256 / 2 && reads * 8 < pages, "%ld pages, %ld reads", pages, reads);
	CHECK(sh->bad == 0, "%ld pages wrong", sh->bad);
	end(other);
}

#define TICK 2l		/* MiB of a program that uses a page in 4 every 10 ms: UML needs 0.1 ms for each whose accessed bit was cleared */
#define QUIET 2l	/* MiB of the realtime program */
#define CROWD 700l	/* MiB of each of the two programs that push all others out */

/* In the new memory cgroup @group: use(@mib of memory). */
static pid_t member(const char *group, long mib, void (*use)(uint64_t *m, long pages))
{
	char procs[64];
	pid_t pid;

	CHECK(mkdir(group, 0755) == 0, "%s", group);
	pid = fork();
	if (pid == 0) {
		uint64_t *m;

		snprintf(procs, sizeof(procs), "%s/cgroup.procs", group);
		put(procs, "%ld", getpid());
		m = mmap(NULL, mib * MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		for (long i = 0; i < mib * 256; i++)
			m[i * 512] = i;
		use(m, mib * 256);
	}
	return pid;
}

static void tick(uint64_t *m, long pages)
{
	struct rusage before, after;

	CHECK(nice(-20) == -20, "nice");	/* it is about its memory, not about the one CPU */
	for (getrusage(RUSAGE_SELF, &before); ; usleep(10000)) {
		double t = now();

		for (long i = 0; i < pages; i += 4)
			sh->bad += m[i * 512] != (uint64_t)i;
		if ((now() - t) * 1000 > sh->worst_ms)
			sh->worst_ms = (now() - t) * 1000;
		getrusage(RUSAGE_SELF, &after);
		sh->read = after.ru_majflt - before.ru_majflt;
		sh->rounds++;
	}
}

static void quiet(uint64_t *m, long pages)
{
	struct sched_param p = { .sched_priority = 10 };

	(void)m, (void)pages;
	CHECK(sched_setscheduler(0, SCHED_FIFO, &p) == 0, "SCHED_FIFO");
	pause();
}

static void crowd(uint64_t *m, long pages)
{
	for (;;)
		for (long i = 0; i < pages; i++)
			m[i * 512]++;
}

static void at_once(void)
{
	pid_t ticks, still, crowds[2];
	long out, lost;

	sh->read = sh->rounds = sh->worst_ms = sh->bad = 0;
	ticks = member("/cg/tick", TICK, tick);
	still = member("/cg/quiet", QUIET, quiet);
	sleep(1);
	out = number("/proc/vmstat", "\npswpout ", 0);
	crowds[0] = member("/cg/crowd0", CROWD, crowd);
	crowds[1] = member("/cg/crowd1", CROWD, crowd);
	sleep(5);
	for (int i = 0; i < 15; i++) {			/* a game's buffers come and go */
		command("take %ld", 150);
		usleep(500000);
		command("free", 0);
		usleep(500000);
	}
	out = (number("/proc/vmstat", "\npswpout ", 0) - out) / 256;
	{
		char file[32];

		snprintf(file, sizeof(file), "/proc/%d/status", still);
		lost = number(file, "VmSwap:", 0);
	}
	printf("RESULT %ld MiB went to the disk meanwhile; the program that wakes every 10 ms: rounds=%ld disk_waits=%ld longest_round_ms=%ld; the realtime one lost %ld KiB\n", out,
	       sh->rounds, sh->read, sh->worst_ms, lost);
	CHECK(out >= CROWD / 4, "too little pressure: %ld MiB", out);
	CHECK(sh->rounds >= 100 && sh->bad == 0, "%ld rounds, %ld pages wrong", sh->rounds, sh->bad);
	CHECK(sh->read == 0, "%ld pages of a program in use were swapped out", sh->read);
	CHECK(lost == 0, "%ld KiB", lost);
	command("free", 0);
	end(crowds[0]);
	end(crowds[1]);
	end(ticks);
	end(still);
}

/* The console's 11.5 GiB with 6.2 GiB of GPU buffers, 9 GiB of program memory, 1.1 of them in use all the time, and 0.5 GiB of page cache: a twelfth of each */
#define FILES_GPU 480l		/* MiB, and 4 more every 10 s */
#define FILES_ZRAM 640l
#define FILES_IDLE 300l		/* programs in the background */
#define FILES_ALWAYS 96l	/* what the game uses all the time */
#define PLACES 1024		/* of the game's world: each has PLACE_PAGES of program memory and a piece of a file */
#define PLACE_PAGES 64
#define PIECE (512l << 10)
#define MOVES 6			/* places it comes to in a step, the last left ones the most likely */
#define NEW_EVERY 3		/* steps: it reads a piece it never read before.  So most of what is reclaimed comes back: on the console four pages in five */
#define FILES_WARM 300
#define FILES_STEPS 1500
#define FILES_STEP_S 0.1

static uint64_t draw(uint64_t *s)
{
	*s ^= *s << 13;
	*s ^= *s >> 7;
	return *s ^= *s << 17;
}

/* Compresses to a third or so, as the game's memory does. */
static uint64_t *memory(long mib)
{
	uint64_t *m = mmap(NULL, mib * MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), s = mib;

	for (long i = 0; i < mib * 256; i++) {
		for (int w = 1; w < 160; w++)
			m[i * 512 + w] = draw(&s);
		m[i * 512] = i;
	}
	return m;
}

static void files(void)
{
	static char piece[PIECE];
	static int order[PLACES];	/* the place it was at last comes first */
	const int fd = open("/dev/ubdc", O_RDONLY);
	long refaults = 0, stolen = 0, back = 0, reads = 0, disk = 0, written = 0, swapped = 0, fresh = PLACES, cache = 0, anon = 0;
	double start = 0, waited = 0, longest = 0, late = 0;
	uint64_t *idle, *always, *world, s = 88172645463325252ull;

	idle = memory(FILES_IDLE);
	CHECK(command("take %ld", FILES_GPU) == 0, "no room");
	always = memory(FILES_ALWAYS);
	world = memory(PLACES * PLACE_PAGES / 256);
	for (int i = 0; i < PLACES; i++)
		order[i] = i;

	for (int step = -FILES_WARM; step < FILES_STEPS; step++) {
		double t = now(), took;

		if (step == 0 || step == -FILES_WARM) {
			start = t;
			waited = longest = late = 0;
			refaults = number("/proc/vmstat", "\nworkingset_refault_file ", 0);
			stolen = number("/proc/vmstat", "\npgsteal_file ", 0);
			swapped = number("/proc/vmstat", "\npgsteal_anon ", 0);
			back = number("/proc/vmstat", "\npswpin ", 0);
			reads = number("/sys/block/ubdc/stat", "", 2);
			disk = number("/sys/block/ubda/stat", "", 0);
			written = number("/sys/block/ubda/stat", "", 6);
			cache = anon = 0;
		}
		if (step % 100 == 0)
			CHECK(command("take %ld", 4) == 0, "no room");
		for (long i = step & 3; i < FILES_ALWAYS * 256; i += 4)
			sh->bad += always[i * 512] != (uint64_t)i;
		for (int move = 0; move < MOVES; move++) {
			/* the nth last place with a probability of 1/n */
			int n = 0, at;
			uint64_t r = draw(&s);

			while (n < 10 && (double)(r >> 32) / 4294967296.0 > (n + 1) / 10.0)
				n++;
			n = (1 << n) - 1 + (int)((r & 0xffffffff) % (1u << n));
			n = n < PLACES ? n : PLACES - 1;
			at = order[n];
			memmove(order + 1, order, n * sizeof(order[0]));
			order[0] = at;
			CHECK(pread(fd, piece, PIECE, at * PIECE) == PIECE, "read");
			for (long i = at * PLACE_PAGES; i < (at + 1) * PLACE_PAGES; i++)
				sh->bad += world[i * 512] != (uint64_t)i;
		}
		if (step % NEW_EVERY == 0)
			CHECK(pread(fd, piece, PIECE, fresh++ * PIECE) == PIECE, "read");
		took = now() - t;
		cache += meminfo("Active(file):") + meminfo("Inactive(file):");
		anon += meminfo("AnonPages:");
		waited += took;
		longest = took > longest ? took : longest;
		t = start + (step < 0 ? step + FILES_WARM + 1 : step + 1) * FILES_STEP_S - now();
		if (t > 0)
			usleep(t * 1e6);
		else if (-t > late)
			late = -t;
	}
	refaults = number("/proc/vmstat", "\nworkingset_refault_file ", 0) - refaults;
	stolen = number("/proc/vmstat", "\npgsteal_file ", 0) - stolen;
	swapped = number("/proc/vmstat", "\npgsteal_anon ", 0) - swapped;
	back = number("/proc/vmstat", "\npswpin ", 0) - back;
	reads = (number("/sys/block/ubdc/stat", "", 2) - reads) / 2048;
	disk = number("/sys/block/ubda/stat", "", 0) - disk;
	written = (number("/sys/block/ubda/stat", "", 6) - written) / 2048;
	printf("RESULT files: s=%.0f refaulted=%ld reclaimed=%ld file_mib_read=%ld of %ld | swapped_out=%ld swapped_in=%ld swap_disk_reads=%ld swap_disk_mib_written=%ld | busy_ms_per_step=%.1f longest=%.0f late=%.0f | cache=%ld anon=%ld zram=%ld free=%ld\n",
	       now() - start, refaults, stolen, reads, (FILES_STEPS * MOVES + FILES_STEPS / NEW_EVERY) * PIECE / MIB, swapped, back, disk, written, waited * 1000 / FILES_STEPS, longest * 1000, late * 1000,
	       cache / FILES_STEPS, anon / FILES_STEPS, number("/sys/block/zram0/mm_stat", "", 2) >> 20, meminfo("MemFree:"));
	CHECK(refaults < 310000, "%ld pages of files were read again", refaults);	/* 242,000 to 261,000; by age alone 358,000 to 386,000 */
	CHECK(sh->bad == 0, "%ld pages wrong", sh->bad);
	for (long i = 0; i < FILES_IDLE * 256; i++)
		sh->bad += idle[i * 512] != (uint64_t)i;
	CHECK(sh->bad == 0, "%ld idle pages wrong", sh->bad);
}

static void swap_on(const char *dev, int flags)
{
	static char page[PAGE];
	uint32_t *h = (uint32_t *)(page + 1024);
	int fd = open(dev, O_RDWR);
	off_t bytes = lseek(fd, 0, SEEK_END);

	h[0] = 1;
	h[1] = bytes / PAGE - 1;
	memcpy(page + PAGE - 10, "SWAPSPACE2", 10);
	CHECK(fd >= 0 && pwrite(fd, page, PAGE, 0) == (ssize_t)PAGE && fsync(fd) == 0, "swap");
	close(fd);
	CHECK(swapon(dev, flags) == 0, "swapon");
}

int main(int argc, char **argv)
{
	static const long rooms[] = { 0, 32, 64, 80, 96, 112, 128 };
	struct state s, t;
	long all, in_use, smallest = -1;
	pid_t used, cold, more, reader;
	double at;

	setvbuf(stdout, NULL, _IOLBF, 0);
	CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0 && mount("dev", "/dev", "devtmpfs", 0, NULL) == 0, "mount");
	mlockall(MCL_CURRENT);
	sh = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	swap_on("/dev/ubda", 0);
	mkdir("/cg", 0755);
	mkdir("/sys", 0755);
	CHECK(mount("sys", "/sys", "sysfs", 0, NULL) == 0, "sysfs");
	CHECK(mount("cg", "/cg", "cgroup2", 0, NULL) == 0, "cgroup2");
	put("/cg/cgroup.subtree_control", "+memory", 0);
	if (argc > 1 && !strcmp(argv[1], "files")) {
		put("/sys/block/zram0/comp_algorithm", "zstd", 0);
		put("/sys/block/zram0/disksize", "%ld", FILES_ZRAM * MIB);
		swap_on("/dev/zram0", SWAP_FLAG_PREFER | 100);
		put("/proc/sys/vm/swappiness", "%ld", 180);
		put("/proc/sys/vm/page-cluster", "%ld", 0);
		put("/proc/sys/vm/watermark_boost_factor", "%ld", 0);
		put("/proc/sys/vm/watermark_scale_factor", "%ld", 125);
		files();
		printf("DONE %d\n", fails);
		reboot(RB_POWER_OFF);
	}
	if (argc > 1 && !strcmp(argv[1], "at_once")) {		/* the last part alone */
		at_once();
		printf("DONE %d\n", fails);
		reboot(RB_POWER_OFF);
	}
	show("nothing runs");

	cold = program(COLD, 0);
	used = program(USED, 1);
	sleep(12);
	s = state();
	show("12 s later");
	printf("RESULT the program in use: rounds=%ld longest_round_ms=%ld\n", sh->rounds, sh->worst_ms);
	all = meminfo("MemFree:") - s.reserve + COLD;
	CHECK(s.idle >= all - SLACK && s.idle <= all + SLACK, "%ld, not %ld", s.idle, all);
	CHECK(s.desktop >= s.idle - 2, "%ld < %ld", s.desktop, s.idle);
	/* new memory is in use */
	more = program(NEW, 0);
	t = state();
	show("another one starts");
	CHECK(t.idle <= s.idle - NEW + SLACK, "%ld after %ld", t.idle, s.idle);
	end(more);
	sleep(1);
	s = state();

	sh->worst_ms = 0;
	at = now();
	CHECK(command("fill", 0) == 0, "a granted buffer found no pages");
	t = state();
	show("a game took all it could");
	printf("RESULT fill seconds=%.1f longest_round_ms=%ld\n", now() - at, sh->worst_ms);
	CHECK(t.gpu >= s.idle - 2 * SLACK, "%ld of %ld", t.gpu, s.idle);
	in_use = sh->rounds;
	show("right after");
	while (sh->rounds < in_use + 4 && now() - at < 15)
		usleep(10000);
	printf("RESULT the program in use had its memory back after %.1f s\n", now() - at);
	CHECK(sh->rounds >= in_use + 4, "the program in use stands still: %ld rounds", sh->rounds - in_use);
	sh->worst_ms = 0;
	sleep(3);
	printf("RESULT beside the full game: longest_round_ms=%ld\n", sh->worst_ms);
	CHECK(sh->worst_ms < 500 && sh->bad == 0, "%ld ms, %ld pages wrong", sh->worst_ms, sh->bad);

	/* its memory is not used any more */
	sh->rest = 1;
	s = state();
	for (at = now(); state().idle < s.idle + USED + CODE - ROOM - SLACK && now() - at < 20; )
		usleep(100000);
	printf("RESULT idle memory is the game's after %.1f s\n", now() - at);
	show("the program rests");
	CHECK(now() - at < 11, "%.1f s", now() - at);
	sh->rest = 0;
	sleep(4);
	s = state();
	end(used);
	usleep(100000);
	show("the program ended");
	CHECK(state().idle >= s.idle + USED - ROOM - SLACK, "%ld after %ld", state().idle, s.idle);
	CHECK(sh->bad == 0, "%ld pages wrong", sh->bad);
	command("free", 0);
	end(cold);

	/* a level loads */
	used = program(USED, 1);
	sleep(3);
	reader = stream();
	sleep(6);
	s = state();
	show("files are streamed");
	all = meminfo("MemFree:") + meminfo("Cached:") + meminfo("Buffers:") - CODE - s.reserve;
	CHECK(s.idle >= all - SLACK, "%ld, not %ld", s.idle, all);
	in_use = sh->read;
	at = now();
	CHECK(command("fill", 0) == 0, "a granted buffer found no pages");
	t = state();
	show("a game took all meanwhile");
	printf("RESULT read %ld MiB before and %ld during the fill of %.1f s\n", in_use, sh->read - in_use, now() - at);
	CHECK(t.gpu >= all - 2 * SLACK, "%ld of %ld", t.gpu, all);
	end(reader);
	command("free", 0);

	/* the kernel's zone */
	more = program(COLD, 1);
	for (unsigned i = 0; i < sizeof(rooms) / sizeof(rooms[0]); i++) {
		int ok;

		CHECK(command("normal %ld", rooms[i]) == 0, "normal %ld", rooms[i]);
		s = state();
		ok = command("kernel %ld", GROWTH) == 0;
		t = state();
		printf("RESULT room=%ld gpu_in_normal=%ld the kernel grew by %d: %s\n", rooms[i], s.gpu, GROWTH, ok ? "survived" : t.oom ? "OUT OF MEMORY, a program would be killed" : "allocation failed");
		if (ok && smallest < 0)
			smallest = rooms[i];
		if (!ok)
			smallest = -1;
		command("free", 0);
	}
	printf("RESULT smallest room that survives: %ld MiB\n", smallest);
	CHECK(command("normal %ld", -1) == 0, "the driver's own rule");
	show("the normal zone is full");
	CHECK(command("kernel %ld", GROWTH) == 0, "the kernel did not survive the driver's own rule");
	command("free", 0);
	CHECK(sh->bad == 0, "%ld pages wrong", sh->bad);
	end(used);
	end(more);

	choice();
	at_once();
	printf("DONE %d\n", fails);
	reboot(RB_POWER_OFF);
	return 0;
}
