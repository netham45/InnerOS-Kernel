/*
 * PID 1 of the test kernel of tests/swap_reclaim_uml_host.py: a game that fills 3 GB more memory than there is, while another of its threads and another program only want
 * to go on.  Three things are timed.  What counts is waiting, not a thread's turn on the one CPU: the first two run before all others, and grow leaves that time out.
 *   lock     the game's other thread: an mprotect() and a page fault that needs no memory, every 2 ms.  It only needs the locks of the address space.
 *   swapin   another program: a random page of 64 MiB that were swapped out before, every 5 ms.
 *   grow     the filling threads themselves: every read() of 64 KiB into new memory (a first write by the program costs UML 0.1 ms per page, too slow for a game).
 * The game fills its memory from one thread as fast as a game loads, then from six with no pause, then from one again while pages that make way for its GPU buffers take
 * every free page: what a thread has reclaimed it gets a page of all the same.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/swap.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096ul
#define MIB (1ul << 20)
#define GAME (3520 * MIB)
#define COLD (64 * MIB)
#define DISK (3584 * MIB)
#define FILLERS 6
#define CHUNK 16		/* pages of one read() */
#define BURST (4 * MIB)		/* every 25 ms = 160 MB/s, less than the disk takes */

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); } } while (0)

struct times { uint32_t us[1 << 20]; unsigned n; };
struct shared { atomic_int stop; struct times swapin; };
static struct shared *sh;
static struct times lock_times, grow_times[FILLERS];
static atomic_int game_stop;

static uint64_t now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000ull + t.tv_nsec / 1000;
}

static void nap_us(unsigned us)
{
	struct timespec t = { us / 1000000, us % 1000000 * 1000 };

	nanosleep(&t, NULL);
}

static void note(struct times *t, uint64_t us)
{
	if (t->n < sizeof(t->us) / sizeof(t->us[0]))
		t->us[t->n++] = us;
}

static int cmp(const void *a, const void *b)
{
	const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

	return x < y ? -1 : x > y;
}

static void show(const char *load, const char *what, struct times *t)
{
	uint64_t sum = 0;
	unsigned late = 0;

	qsort(t->us, t->n, sizeof(t->us[0]), cmp);
	for (unsigned i = 0; i < t->n; i++) {
		sum += t->us[i];
		late += t->us[i] > 16000;
	}
	printf("RESULT %s %s n=%u avg_us=%lu p99_us=%u max_us=%u over_16ms=%u\n", load, what, t->n, t->n ? (unsigned long)(sum / t->n) : 0,
	       t->n ? t->us[t->n - 1 - t->n / 100] : 0, t->n ? t->us[t->n - 1] : 0, late);
	t->n = 0;
}

static long vmstat(const char *name)
{
	static char buf[16384];
	int fd = open("/proc/vmstat", O_RDONLY);
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	char key[64], *p;

	close(fd);
	buf[n > 0 ? n : 0] = 0;
	snprintf(key, sizeof(key), "\n%s ", name);
	p = strstr(buf, key);
	return p ? atol(p + strlen(key)) : -1;
}

static void first(int prio)
{
	struct sched_param p = { .sched_priority = prio };

	CHECK(sched_setscheduler(0, SCHED_FIFO, &p) == 0);
}

static void *other_thread(void *arg)
{
	char *m = mmap(NULL, 4 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	int on = 0;

	(void)arg;
	first(50);
	while (!game_stop) {
		uint64_t t = now_us();

		mprotect(m + 2 * PAGE, PAGE, (on = !on) ? PROT_READ : PROT_READ | PROT_WRITE);
		madvise(m, PAGE, MADV_DONTNEED);
		(void)*(volatile char *)m;		/* the zero page */
		note(&lock_times, now_us() - t);
		nap_us(2000);
	}
	munmap(m, 4 * PAGE);
	return NULL;
}

static uint64_t word(size_t page, unsigned round)
{
	return (page + 1) * 0x9e3779b97f4a7c15ull ^ round;
}

/* How long the thread whose schedstat this is could have run and had no CPU. */
static uint64_t queued_us(int fd)
{
	char buf[96];
	unsigned long long ran, queued;
	ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);

	buf[n > 0 ? n : 0] = 0;
	CHECK(sscanf(buf, "%llu %llu", &ran, &queued) == 2);
	return queued / 1000;
}

static struct fill { uint64_t *m; size_t from, to; unsigned round, n; int paced; } fills[FILLERS];

static void *fill(void *arg)
{
	const struct fill *f = arg;
	const int stat = open("/proc/thread-self/schedstat", O_RDONLY), file = memfd_create("level", 0);
	uint64_t *data, next, before;

	CHECK(ftruncate(file, CHUNK * PAGE) == 0);
	data = mmap(NULL, CHUNK * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
	CHECK(data != MAP_FAILED && mlock(data, CHUNK * PAGE) == 0);
	next = now_us();
	before = queued_us(stat);
	for (size_t i = f->from; i < f->to; i += CHUNK) {
		uint64_t t, queued;

		for (size_t n = 0; n < CHUNK; n++)
			data[n * 512] = word(i + n, f->round);
		t = now_us();
		if (pread(file, f->m + i * 512, CHUNK * PAGE, 0) != (ssize_t)(CHUNK * PAGE))
			CHECK(!"read");
		t = now_us() - t;
		queued = queued_us(stat);
		note(&grow_times[f->n], t > queued - before ? t - (queued - before) : 0);
		before = queued;
		if (f->paced && (i + CHUNK) % (BURST / PAGE) == 0) {
			t = now_us();
			next += 25000;
			if (next > t)
				nap_us(next - t);
		}
	}
	munmap(data, CHUNK * PAGE);
	close(file);
	close(stat);
	return NULL;
}

/* The desktop: its memory has been swapped out, and it comes back to a page now and then. */
static void desktop(int ready)
{
	uint64_t *m = mmap(NULL, COLD, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	unsigned seed = 1, pages = COLD / PAGE;

	for (unsigned i = 0; i < pages; i++)
		m[i * 512] = word(i, 0);
	if (madvise(m, COLD, MADV_PAGEOUT))
		printf("FAIL pageout %d\n", errno);
	first(40);
	if (write(ready, "x", 1) != 1)
		_exit(1);
	while (!sh->stop) {
		unsigned i = rand_r(&seed) % pages;
		uint64_t t = now_us(), got = m[i * 512];

		note(&sh->swapin, now_us() - t);
		if (got != word(i, 0)) {
			printf("FAIL the desktop's page %u came back wrong\n", i);
			_exit(1);
		}
		nap_us(5000);
	}
	_exit(0);
}

static void moves(void)
{
	int fd = open("/proc/moves", O_WRONLY);

	CHECK(fd >= 0 && write(fd, "1", 1) == 1);
	close(fd);
}

static void load(const char *name, unsigned round, unsigned threads)
{
	const long out = vmstat("pswpout"), stall = vmstat("allocstall_movable") + vmstat("allocstall_normal");
	const size_t pages = GAME / PAGE;
	uint64_t *m = mmap(NULL, GAME, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), start = now_us();
	pthread_t t, filler[FILLERS];
	long stalls, outs;
	size_t bad = 0;

	game_stop = 0;
	CHECK(m != MAP_FAILED && pthread_create(&t, NULL, other_thread, NULL) == 0);
	for (unsigned i = 0; i < threads; i++) {
		fills[i] = (struct fill){ m, pages / CHUNK * i / threads * CHUNK, pages / CHUNK * (i + 1) / threads * CHUNK, round, i, threads == 1 };
		CHECK(pthread_create(&filler[i], NULL, fill, &fills[i]) == 0);
	}
	for (unsigned i = 0; i < threads; i++)
		pthread_join(filler[i], NULL);
	start = now_us() - start;
	game_stop = 1;
	pthread_join(t, NULL);
	stalls = vmstat("allocstall_movable") + vmstat("allocstall_normal") - stall;
	outs = vmstat("pswpout") - out;
	printf("RESULT %s load ms=%lu swapped_out_mib=%ld reclaim_by_programs=%ld\n", name, (unsigned long)start / 1000, outs / 256, stalls);
	show(name, "lock", &lock_times);
	for (unsigned i = 1; i < threads; i++) {
		memcpy(grow_times[0].us + grow_times[0].n, grow_times[i].us, grow_times[i].n * sizeof(uint32_t));
		grow_times[0].n += grow_times[i].n;
		grow_times[i].n = 0;
	}
	show(name, "grow", grow_times);
	for (size_t i = 0; i < pages; i += 101)		/* all of them would take the disk minutes */
		bad += m[i * 512] != word(i, round);
	CHECK(bad == 0);
	CHECK(outs * PAGE >= 3000000000ul);
	munmap(m, GAME);
}

static void swap_on(const char *dev, unsigned long bytes)
{
	static char page[PAGE];
	uint32_t *h = (uint32_t *)(page + 1024);
	int fd = open(dev, O_RDWR);

	h[0] = 1;
	h[1] = bytes / PAGE - 1;
	memcpy(page + PAGE - 10, "SWAPSPACE2", 10);
	CHECK(fd >= 0 && write(fd, page, PAGE) == (ssize_t)PAGE && fsync(fd) == 0);
	close(fd);
	CHECK(swapon(dev, 0) == 0);
}

/*
 * With disk.root=1: a program changes a few pages of a file it has mapped, as systemd's journal does, while another writes all it can into the same file and others read.
 * Writeback comes past those pages with the disk full of the other's writes, and keeps the page it is at locked until it may send it: the program's page fault waits for that.
 * It may once there is room for a write, not only when the last one is done: one of them is late every two seconds.
 */
static void *reader(void *arg)
{
	const int fd = open("/dev/vda", O_RDONLY | O_DIRECT);
	unsigned seed = 1 + (long)arg;
	void *page = NULL;

	CHECK(posix_memalign(&page, PAGE, PAGE) == 0);
	while (!game_stop)
		if (pread(fd, page, PAGE, rand_r(&seed) % (GAME / PAGE) * PAGE) != (ssize_t)PAGE)
			CHECK(!"read");
	close(fd);
	return NULL;
}

static void *writer(void *arg)
{
	const int fd = open("/dev/vda", O_RDWR);
	uint64_t *data = calloc(1, MIB);

	(void)arg;
	for (unsigned n = 0; !game_stop; n++) {
		data[0] = n;
		if (pwrite(fd, data, MIB, n % 64 * MIB) != (ssize_t)MIB)
			CHECK(!"write");
		nap_us(2000);
	}
	close(fd);
	return NULL;
}

static void put(const char *name, const char *value)
{
	const int fd = open(name, O_WRONLY);

	CHECK(fd >= 0 && write(fd, value, strlen(value)) == (ssize_t)strlen(value));
	close(fd);
}

static void mapped(void)
{
	enum { PAGES = 8, READERS = 12, SECONDS = 15 };
	const int fd = open("/dev/vda", O_RDWR);
	uint64_t *m = mmap(NULL, 2 * PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 65 * MIB), end = now_us() + SECONDS * 1000000ull;
	pthread_t t[READERS + 1];

	CHECK(m != MAP_FAILED);
	put("/proc/sys/vm/dirty_bytes", "268435456");		/* no one is made to wait for writing too much: that is not what is timed */
	put("/proc/sys/vm/dirty_background_bytes", "4194304");
	for (long i = 0; i <= READERS; i++)
		CHECK(pthread_create(&t[i], NULL, i ? reader : writer, (void *)i) == 0);
	first(50);
	for (unsigned n = 1; now_us() < end; n++) {
		uint64_t start = now_us();

		m[n % PAGES * 2 * 512] = n;		/* every second page: neighbours would go to the disk together */
		note(&lock_times, now_us() - start);
		nap_us(500);
	}
	game_stop = 1;
	for (int i = 0; i <= READERS; i++)
		pthread_join(t[i], NULL);
	printf("RESULT root written_mib=%ld\n", vmstat("nr_written") / 256);
	show("root", "mapped", &lock_times);
}

/*
 * With disk.root=1 and swap on another disk: a program locks all the memory there is, so there is nothing to swap out though swap is free, while another writes to a file all
 * the time.  Pages under way to a disk are not a reason to wait then: the first one is killed, as without the writes, and the other goes on.
 */
static void locked(void)
{
	enum { SECONDS = 30 };
	const int fd = open("/dev/vda", O_RDWR);
	uint64_t *m = mmap(NULL, 32 * MIB, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), start, n = 0;
	struct sysinfo si;
	int st = 0;
	pid_t pid;

	CHECK(m != MAP_FAILED && mlock(m, 32 * MIB) == 0);
	swap_on("/dev/ubda", 1024 * MIB);
	pid = fork();
	if (pid == 0) {
		put("/proc/self/oom_score_adj", "1000");
		for (;;)
			if (mmap(NULL, MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_LOCKED | MAP_POPULATE, -1, 0) == MAP_FAILED)
				_exit(1);
	}
	for (start = now_us(); waitpid(pid, &st, WNOHANG) == 0 && now_us() - start < SECONDS * 1000000ull; n++) {
		m[n % 8192 * 512] = n;		/* its pages are locked in memory: it needs no more to go on */
		CHECK(sync_file_range(fd, n % 8192 * PAGE, PAGE, SYNC_FILE_RANGE_WRITE) == 0);
		nap_us(200);
	}
	CHECK(sysinfo(&si) == 0);
	printf("RESULT locked ms=%lu status=%x swap_free_mib=%ld written_mib=%ld\n", (unsigned long)(now_us() - start) / 1000, st, (long)(si.freeswap * si.mem_unit / MIB), vmstat("nr_written") / 256);
	CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
}

int main(int argc, char **argv)
{
	int p[2], st;
	char c;
	pid_t pid;

	setvbuf(stdout, NULL, _IOLBF, 0);
	CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0 && mount("dev", "/dev", "devtmpfs", 0, NULL) == 0);
	mlockall(MCL_CURRENT | MCL_ONFAULT);
	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	memset(sh, 1, sizeof(*sh));		/* in memory, and locked there, before anything is timed */
	memset(sh, 0, sizeof(*sh));
	memset(&lock_times, 0, sizeof(lock_times));
	CHECK(mlock(sh, sizeof(*sh)) == 0);
	if (argc > 1 && !strcmp(argv[1], "root")) {
		mapped();
		printf("DONE %d\n", fails);
		reboot(RB_POWER_OFF);
	}
	if (argc > 1 && !strcmp(argv[1], "locked")) {
		locked();
		printf("DONE %d\n", fails);
		reboot(RB_POWER_OFF);
	}
	swap_on("/dev/vda", DISK);
	for (int n = 0; n < 3; n++) {
		const char *name = (const char *[]){ "game-like", "six-threads", "buffers" }[n];

		sh->stop = 0;
		CHECK(pipe(p) == 0);
		pid = fork();
		if (pid == 0)
			desktop(p[1]);
		CHECK(read(p[0], &c, 1) == 1);
		if (n == 2)
			moves();
		load(name, n + 1, n == 1 ? FILLERS : 1);
		if (n == 2)
			moves();
		sh->stop = 1;
		CHECK(waitpid(pid, &st, 0) == pid && st == 0);
		show(name, "swapin", &sh->swapin);
		close(p[0]);
		close(p[1]);
	}
	printf("DONE %d\n", fails);
	reboot(RB_POWER_OFF);
	return 0;
}
