/*
 * PID 1 of the test kernel of tests/storage_uml_host.py.  Three filesystems are written to all the time: btrfs (disk 0, like Bazzite's), ext4 (disk 1, a second
 * drive) and ext4 in a file on the btrfs one.  Every order of what the host asks for is played, the disks are cut off, and what is left on them is mounted
 * without any recovery and compared with what had been written before the request.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { ROOT, STICK, IMAGE, FS };
#define KEEP 400		/* files each writer leaves behind */
#define LAST 40			/* the last of them are compared: the writer goes on until the disks stand */
#define FILE_MAX 65536

static const char *const names[FS] = { "btrfs", "ext4", "loop" }, *const at[FS] = { "/root", "/stick", "/image" };
static volatile unsigned *written;	/* per filesystem: files that are complete */
static int fails;
static const char *scenario = "start";
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL %s: line %d: %s (errno %d)\n", scenario, __LINE__, #c, errno); } } while (0)
#define MUST(c) do { if (!(c)) { printf("FAIL %s: line %d: %s (errno %d)\n", scenario, __LINE__, #c, errno); reboot(RB_POWER_OFF); } } while (0)

static void ctl(const char *cmd)
{
	int fd = open("/proc/storage_test", O_WRONLY);

	MUST(fd >= 0 && write(fd, cmd, strlen(cmd)) == (ssize_t)strlen(cmd));
	close(fd);
}

static int answer(void)
{
	char buf[64] = { 0 };
	int fd = open("/proc/storage_test", O_RDONLY);

	MUST(fd >= 0 && read(fd, buf, sizeof(buf) - 1) > 0);
	close(fd);
	return atoi(buf);
}

static long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int answer_within(int ms)
{
	const long end = now_ms() + ms;
	int r;

	while ((r = answer()) > 0 && now_ms() < end)
		usleep(1000);
	return r;
}

static size_t content(int fs, unsigned n, char *buf)
{
	uint32_t x = n * 2654435761u + fs + 1;
	const size_t len = 1 + x % (FILE_MAX - 8);

	for (size_t i = 0; i < len + 4; i += 4) {
		x = x * 1103515245 + 12345;
		memcpy(buf + i, &x, 4);
	}
	return len;
}

static void writer(int fs)
{
	static char buf[FILE_MAX];
	char path[64];

	for (unsigned n = written[fs] + 1;; n++) {
		const size_t len = content(fs, n, buf);
		int fd;

		snprintf(path, sizeof(path), "%s/f%u", at[fs], n);
		fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd < 0 || write(fd, buf, len) != (ssize_t)len || close(fd))
			_exit(1);
		written[fs] = n;
		if (n > KEEP) {
			snprintf(path, sizeof(path), "%s/f%u", at[fs], n - KEEP);
			unlink(path);
		}
		usleep(2000);
	}
}

/* Writers go on: the filesystem is not frozen. */
static int moves(int fs)
{
	const unsigned n = written[fs];
	const long end = now_ms() + 5000;

	while (written[fs] < n + 3 && now_ms() < end)
		usleep(1000);
	return written[fs] >= n + 3;
}

static int stands(int fs)
{
	const unsigned n = written[fs];

	usleep(50000);
	return written[fs] == n;
}

static uint64_t raw(const char *dev, off_t pos, int len)
{
	uint64_t v = 0;
	int fd = open(dev, O_RDONLY);

	MUST(fd >= 0 && pread(fd, &v, len, pos) == len);
	close(fd);
	return v;
}

/* The filesystem's own mark that nothing has to be recovered: ext4's "needs recovery" flag, btrfs's log tree. */
static int clean(int fs, const char *dev)
{
	return fs == ROOT ? raw(dev, 65536 + 0x60, 8) == 0 : !(raw(dev, 1024 + 0x60, 4) & 4);
}

static int same(int fs, const char *dir, unsigned n)
{
	static char want[FILE_MAX], got[FILE_MAX];
	const size_t len = content(fs, n, want);
	char path[64];
	ssize_t r;
	int fd;

	snprintf(path, sizeof(path), "%s/f%u", dir, n);
	fd = open(path, O_RDONLY);
	r = fd < 0 ? -1 : read(fd, got, sizeof(got));
	if (fd >= 0)
		close(fd);
	if (r != (ssize_t)len || memcmp(want, got, len)) {
		printf("FAIL %s: %s: file %u: %zd of %zu bytes%s\n", scenario, names[fs], n, r, len, r == (ssize_t)len ? ", other content" : "");
		return 0;
	}
	return 1;
}

static void compare(int fs, const char *dir, unsigned upto)
{
	for (unsigned n = upto - LAST + 1; n <= upto; n++)
		if (!same(fs, dir, n)) {
			fails++;
			return;
		}
}

static int loop_attach(const char *file, int ro)
{
	int ctl_fd = open("/dev/loop-control", O_RDWR), n = ioctl(ctl_fd, LOOP_CTL_GET_FREE), fd, img;
	char dev[32];

	snprintf(dev, sizeof(dev), "/dev/loop%d", n);
	fd = open(dev, ro ? O_RDONLY : O_RDWR);
	img = open(file, ro ? O_RDONLY : O_RDWR);
	MUST(n >= 0 && fd >= 0 && img >= 0 && !ioctl(fd, LOOP_SET_FD, img));
	close(img);
	close(fd);
	close(ctl_fd);
	return n;
}

static void loop_detach(int n)
{
	char dev[32];
	int fd;

	snprintf(dev, sizeof(dev), "/dev/loop%d", n);
	fd = open(dev, O_RDONLY);
	CHECK(fd >= 0 && !ioctl(fd, LOOP_CLR_FD, 0));
	close(fd);
}

/* The console is gone now: what is on disk `fs`, without any recovery? */
static void check_cut(int fs, const unsigned *upto, int with_image)
{
	char cmd[16];

	snprintf(cmd, sizeof(cmd), "cut %d 2", fs);
	ctl(cmd);
	if (!clean(fs, "/dev/tdisk2")) {
		fails++;
		printf("FAIL %s: %s is not marked clean\n", scenario, names[fs]);
	}
	if (mount("/dev/tdisk2", "/cut", fs == ROOT ? "btrfs" : "ext4", MS_RDONLY, fs == ROOT ? "rescue=nologreplay" : "noload")) {
		fails++;
		printf("FAIL %s: %s does not mount (errno %d)\n", scenario, names[fs], errno);
		return;
	}
	compare(fs, "/cut", upto[fs]);
	if (with_image) {
		const int n = loop_attach("/cut/image", 1);
		char dev[32];

		snprintf(dev, sizeof(dev), "/dev/loop%d", n);
		CHECK(clean(IMAGE, dev));
		if (mount(dev, "/cut2", "ext4", MS_RDONLY, "noload"))
			CHECK(!"the image mounts");
		else {
			compare(IMAGE, "/cut2", upto[IMAGE]);
			CHECK(!umount("/cut2"));
		}
		loop_detach(n);
	}
	CHECK(!umount("/cut"));
}

static void so_far(unsigned *upto)
{
	for (int fs = 0; fs < FS; fs++)
		upto[fs] = written[fs];
}

/* Letters: b = to the background, w = the warning (answered before the next letter), W = the warning and the next event at once, k = the kill's or the reboot's
 * own freeze, r = back again, x = cut off here. */
static void play(const char *name, const char *events)
{
	unsigned upto[FS];

	scenario = name;
	so_far(upto);
	for (const char *e = events; *e; e++) {
		if (*e == 'b' || *e == 'r') {
			ctl("sync");
			if (*e == 'r')
				CHECK(moves(ROOT) && moves(STICK) && moves(IMAGE));
		} else if (*e == 'x') {
			CHECK(stands(ROOT) && stands(STICK) && stands(IMAGE));
			check_cut(ROOT, upto, 1);
			check_cut(STICK, upto, 0);
		} else {
			if (e == events || e[-1] == 'b' || e[-1] == 'r')
				so_far(upto);
			ctl("freeze");
			if (*e != 'W')
				CHECK(answer_within(12000) == 0);
		}
	}
	ctl("sync");
	CHECK(answer_within(12000) == 0);
	CHECK(moves(ROOT) && moves(STICK) && moves(IMAGE));
	printf("RESULT %s %s\n", name, fails ? "FAIL" : "PASS");
}

static void load_image(const char *file, const char *to, off_t size)
{
	static char buf[1 << 20], zero[1 << 20];
	int in = open(file, O_RDONLY), out = open(to, O_WRONLY | O_CREAT, 0644);
	off_t pos = 0;
	ssize_t n;

	MUST(in >= 0 && out >= 0);
	while ((n = read(in, buf, sizeof(buf))) > 0) {
		if (memcmp(buf, zero, n))
			MUST(pwrite(out, buf, n, pos) == n);
		pos += n;
	}
	MUST(n == 0 && pos == size);
	if (!strncmp(to, "/dev/", 5))
		MUST(!fsync(out));
	else
		MUST(!ftruncate(out, size));
	close(in);
	close(out);
}

int main(void)
{
	static const struct { const char *name, *events; } orders[] = {
		{ "close", "bwx" }, { "close_from_the_game", "wx" }, { "warning_right_after_the_background", "bWwx" }, { "rest_mode", "bwr" },
		{ "rest_mode_then_close", "bwrwx" }, { "rest_mode_power_lost", "wxr" }, { "two_warnings", "wwx" }, { "warning_during_the_first", "Wwx" },
		{ "killed_after_the_warning", "wkx" }, { "killed_during_the_freeze", "Wkx" }, { "killed_without_a_warning", "kx" },
		{ "back_and_warned_again_at_once", "wbwx" }, { "back_during_the_freeze", "Wrwx" }, { "back_and_warned_again_during_the_freeze", "WbWbWbwx" }, { "to_and_fro", "bWbWbWbWbWbwx" },
	};
	unsigned upto[FS];
	pid_t pid[FS];
	char dev[32];

	setvbuf(stdout, NULL, _IOLBF, 0);
	MUST(!mount("proc", "/proc", "proc", 0, NULL) && !mount("dev", "/dev", "devtmpfs", 0, NULL) && !mount("none", "/host", "hostfs", 0, WORK));
	load_image("/host/btrfs.img", "/dev/tdisk0", 256 << 20);
	load_image("/host/ext4.img", "/dev/tdisk1", 256 << 20);
	/* nothing reaches the disks by itself within this test */
	MUST(!mount("/dev/tdisk0", at[ROOT], "btrfs", 0, "commit=300") && !mount("/dev/tdisk1", at[STICK], "ext4", 0, "commit=300"));
	load_image("/host/image.img", "/root/image", 32 << 20);
	snprintf(dev, sizeof(dev), "/dev/loop%d", loop_attach("/root/image", 0));
	MUST(!mount(dev, at[IMAGE], "ext4", 0, "commit=300"));
	sync();
	written = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	for (int fs = 0; fs < FS; fs++)
		if (!(pid[fs] = fork()))
			writer(fs);
	while (written[ROOT] < 2 * LAST || written[STICK] < 2 * LAST || written[IMAGE] < 2 * LAST)
		usleep(1000);

	/* without a freeze this test sees the loss */
	ctl("cut 1 2");
	MUST(!clean(STICK, "/dev/tdisk2"));

	for (unsigned i = 0; i < sizeof(orders) / sizeof(orders[0]); i++)
		play(orders[i].name, orders[i].events);

	/* a drive that hangs: no answer, but the other one is safe, comes back at once, and is safe at the next warning too */
	scenario = "a_disk_hangs";
	ctl("hang 1");
	for (int round = 0; round < 3; round++) {
		so_far(upto);
		ctl("freeze");
		CHECK(answer_within(4000) == 1);
		CHECK(stands(ROOT) && stands(IMAGE));
		check_cut(ROOT, upto, 1);
		ctl("sync");
		CHECK(moves(ROOT) && moves(IMAGE));
		CHECK(answer() == 1);
	}
	ctl("go 1");
	CHECK(answer_within(12000) == 0);
	CHECK(moves(ROOT) && moves(STICK) && moves(IMAGE));
	printf("RESULT %s %s\n", scenario, fails ? "FAIL" : "PASS");
	play("after_the_hang", "bwx");

	/* it hangs only while the console rests */
	scenario = "a_disk_hangs_at_the_resume";
	ctl("freeze");
	CHECK(answer_within(12000) == 0);
	ctl("hang 1");
	ctl("sync");
	CHECK(moves(ROOT) && moves(IMAGE));
	so_far(upto);
	ctl("freeze");
	usleep(3000000);
	CHECK(stands(ROOT) && stands(IMAGE));
	check_cut(ROOT, upto, 1);
	ctl("go 1");
	ctl("sync");
	CHECK(answer_within(12000) == 0);
	CHECK(moves(ROOT) && moves(STICK) && moves(IMAGE));
	printf("RESULT %s %s\n", scenario, fails ? "FAIL" : "PASS");

	/* a disk that is gone, as for an old core whose disks a new one took: an error, and the other one is safe */
	scenario = "a_disk_is_gone";
	ctl("fail 1");
	so_far(upto);
	ctl("freeze");
	CHECK(answer_within(12000) < 0);
	CHECK(stands(ROOT) && stands(IMAGE));
	check_cut(ROOT, upto, 1);
	ctl("sync");
	CHECK(answer_within(12000) <= 0);
	CHECK(moves(ROOT) && moves(IMAGE));
	printf("RESULT %s %s\n", scenario, fails ? "FAIL" : "PASS");

	for (int fs = 0; fs < FS; fs++)
		kill(pid[fs], SIGKILL);
	printf("DONE %d\n", fails);
	reboot(RB_POWER_OFF);
	return 0;
}
