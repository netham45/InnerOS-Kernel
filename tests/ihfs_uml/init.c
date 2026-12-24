/* PID 1 of the test kernel of tests/ihfs_uml_host.py: mounts innerhostfs over the stub host and checks what a program and the host see. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fails;
static const char *scenario;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL %s: line %d: %s (errno %d)\n", scenario, __LINE__, #c, errno); } } while (0)

static void ctl(const char *cmd)
{
	int fd = open("/proc/ihfs_test", O_WRONLY);

	if (write(fd, cmd, strlen(cmd)) < 0)
		printf("FAIL ctl %s\n", cmd);
	close(fd);
}

static long counter(const char *name)
{
	char buf[1024] = { 0 }, *p;
	int fd = open("/proc/ihfs_test", O_RDONLY);
	long v = -1;

	if (read(fd, buf, sizeof(buf) - 1) > 0 && (p = strstr(buf, name)))
		v = atol(p + strlen(name) + 1);
	close(fd);
	return v;
}

static long slurp(const char *path, char *buf, long cap)
{
	int fd = open(path, O_RDONLY);
	long n = 0, r = 0;

	if (fd < 0)
		return -1;
	while (n < cap && (r = read(fd, buf + n, cap - n)) > 0)
		n += r;
	close(fd);
	return r < 0 ? -1 : n;
}

static char big[2 << 20], got[2 << 20];

/* 1: a stat that runs while the file is appended to must not move its size back. */
static void append_stat_race(void)
{
	long n;
	pid_t child;
	int fd, i;

	fd = open("/mnt/log", O_WRONLY | O_APPEND);
	CHECK(fd >= 0);
	CHECK(write(fd, "AAA", 3) == 3 && fsync(fd) == 0);
	ctl("reset");
	child = fork();
	if (child == 0) {
		struct stat st;

		prctl(PR_SET_NAME, "staller");
		_exit(stat("/mnt/log", &st) != 0);
	}
	/* The lookup's stat, then getattr's: each is held with the size from before the append that runs meanwhile. */
	for (i = 1; i <= 2; i++) {
		while (counter("held") < i)
			usleep(1000);
		CHECK(write(fd, i == 1 ? "BBB" : "CCC", 3) == 3 && fsync(fd) == 0);
		ctl("release");
	}
	CHECK(waitpid(child, NULL, 0) == child);
	CHECK(write(fd, "DDD", 3) == 3);
	CHECK(close(fd) == 0);
	n = slurp("/proc/ihfs_host/log", got, sizeof(got));
	CHECK(n == 4096 + 12);
	CHECK(n == 4096 + 12 && !memcmp(got + 4096, "AAABBBCCCDDD", 12));
}

/* 2: small writes reach the host gathered into 64 KiB blocks, none crossing one. */
static void gathered_writes(void)
{
	int fd, i;
	long off;

	for (i = 0; i < (int)sizeof(big); i++)
		big[i] = (char)(i * 31 + (i >> 12));
	ctl("reset");
	fd = open("/mnt/seq", O_WRONLY | O_CREAT, 0644);
	CHECK(fd >= 0);
	for (off = 0; off < 1 << 20; off += 4096)
		CHECK(write(fd, big + off, 4096) == 4096);
	CHECK(close(fd) == 0);
	CHECK(counter("writes") >= 16 && counter("writes") <= 24);
	CHECK(counter("write_max") == 65536);
	CHECK(counter("crossing") == 0);
	CHECK(slurp("/proc/ihfs_host/seq", got, sizeof(got)) == 1 << 20 && !memcmp(got, big, 1 << 20));
}

/* 3: writes of part of a page keep the rest of the file byte for byte. */
static void partial_page(void)
{
	int fd, i;

	for (i = 0; i < 20000; i++)
		big[i] = (char)(i * 7);
	fd = open("/mnt/part", O_WRONLY);
	CHECK(fd >= 0);
	CHECK(pwrite(fd, "0123456789", 10, 5000) == 10);
	CHECK(pwrite(fd, "tail", 4, 19999) == 4);
	CHECK(pwrite(fd, "far", 3, 40000) == 3);
	CHECK(close(fd) == 0);
	memcpy(big + 5000, "0123456789", 10);
	memcpy(big + 19999, "tail", 4);
	memset(big + 20003, 0, 40003 - 20003);
	memcpy(big + 40000, "far", 3);
	CHECK(slurp("/proc/ihfs_host/part", got, sizeof(got)) == 40003 && !memcmp(got, big, 40003));
}

/* 4: a shared mapping written after the descriptor was closed still reaches the host. */
static void mmap_write(void)
{
	int fd = open("/mnt/map", O_RDWR | O_CREAT, 0644);
	char *p;

	CHECK(fd >= 0 && ftruncate(fd, 200000) == 0);
	p = mmap(NULL, 200000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(p != MAP_FAILED);
	CHECK(close(fd) == 0);
	memset(p + 1000, 'm', 150000);
	CHECK(munmap(p, 200000) == 0);
	CHECK(slurp("/proc/ihfs_host/map", got, sizeof(got)) == 200000 && got[999] == 0 && got[1000] == 'm' && got[150999] == 'm' && got[151000] == 0);
}

/* 5: fsync of a file and of its directory reach the host. */
static void fsync_reaches_host(void)
{
	int fd, dir;

	ctl("reset");
	fd = open("/mnt/sync", O_WRONLY | O_CREAT, 0644);
	CHECK(fd >= 0 && write(fd, "s", 1) == 1);
	CHECK(fsync(fd) == 0);
	CHECK(counter("fsyncs") == 1);
	CHECK(slurp("/proc/ihfs_host/sync", got, sizeof(got)) == 1);
	CHECK(fdatasync(fd) == 0);
	CHECK(counter("fsyncs") == 2);
	dir = open("/mnt", O_RDONLY | O_DIRECTORY);
	CHECK(dir >= 0 && fsync(dir) == 0);
	CHECK(counter("fsyncs") == 3);
	close(dir);
	close(fd);
}

/* 6: a host that answers "busy" (-EAGAIN) is asked again; no call fails. */
static void busy_host(void)
{
	struct stat st;
	int fd;

	ctl("reset");
	ctl("eagain 30");
	CHECK(stat("/mnt/eagain", &st) == 0 && st.st_size == 10);
	ctl("eagain 30");
	CHECK(slurp("/mnt/eagain", got, sizeof(got)) == 10 && !memcmp(got, "still here", 10));
	fd = open("/mnt/eagain", O_WRONLY);
	CHECK(fd >= 0 && write(fd, "STILL", 5) == 5);
	ctl("eagain 30");
	CHECK(fsync(fd) == 0);
	CHECK(close(fd) == 0);
	CHECK(slurp("/proc/ihfs_host/eagain", got, sizeof(got)) == 10 && !memcmp(got, "STILL here", 10));
	CHECK(counter("eagains") >= 60);
	ctl("eagain 0");
}

/* 7: truncate, rename and unlink with data not written back yet. */
static void dirty_name_changes(void)
{
	int fd, i;

	for (i = 0; i < 300000; i++)
		big[i] = (char)(i * 13);
	fd = open("/mnt/trunc", O_WRONLY | O_CREAT, 0644);
	CHECK(fd >= 0 && write(fd, big, 300000) == 300000);
	CHECK(ftruncate(fd, 10000) == 0);
	CHECK(pwrite(fd, "z", 1, 70000) == 1);
	CHECK(close(fd) == 0);
	memset(big + 10000, 0, 60000);
	big[70000] = 'z';
	CHECK(slurp("/proc/ihfs_host/trunc", got, sizeof(got)) == 70001 && !memcmp(got, big, 70001));

	fd = open("/mnt/ren", O_WRONLY | O_CREAT, 0644);
	CHECK(fd >= 0 && write(fd, big, 100000) == 100000);
	CHECK(rename("/mnt/ren", "/mnt/ren2") == 0);
	CHECK(write(fd, big + 100000, 100000) == 100000);
	CHECK(fsync(fd) == 0);
	CHECK(close(fd) == 0);
	CHECK(slurp("/proc/ihfs_host/ren2", got, sizeof(got)) == 200000 && !memcmp(got, big, 200000));

	fd = open("/mnt/del", O_WRONLY | O_CREAT, 0644);
	CHECK(fd >= 0 && write(fd, big, 100000) == 100000);
	CHECK(unlink("/mnt/del") == 0);
	CHECK(fsync(fd) == 0);
	CHECK(close(fd) == 0);
	CHECK(slurp("/proc/ihfs_host/del", got, sizeof(got)) == -1);
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static pid_t spawn_prog(int *errfd)
{
	int p[2];
	pid_t child;

	if (pipe(p))
		return -1;
	child = fork();
	if (child == 0) {
		char *argv[] = { "prog", NULL };
		int e;

		close(p[0]);
		fcntl(p[1], F_SETFD, FD_CLOEXEC);
		execv("/mnt/prog", argv);
		e = errno;
		if (write(p[1], &e, sizeof(e)) < 0)
			_exit(2);
		_exit(1);
	}
	close(p[1]);
	*errfd = p[0];
	return child;
}

/* 8: a host loader that takes nothing: the exec waits, dies on kill -9, and gives up by itself. */
static void stuck_loader(void)
{
	int st = 0, fd, e = 0;
	double t;
	pid_t c;

	ctl("reset");
	ctl("stuck 0");
	c = spawn_prog(&fd);
	CHECK(waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0);
	close(fd);
	CHECK(counter("starts") == 1 && counter("closes") == 1);

	ctl("reset");
	ctl("stuck 1");
	c = spawn_prog(&fd);
	sleep(2);
	CHECK(waitpid(c, &st, WNOHANG) == 0);	/* still inside execve */
	t = now();
	kill(c, SIGKILL);
	CHECK(waitpid(c, &st, 0) == c && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
	CHECK(now() - t < 1.0);
	CHECK(counter("closes") == 1);
	close(fd);

	ctl("reset");
	t = now();
	c = spawn_prog(&fd);
	CHECK(read(fd, &e, sizeof(e)) == sizeof(e) && e == ETIMEDOUT);
	CHECK(now() - t > 25 && now() - t < 60);
	CHECK(waitpid(c, &st, 0) == c);
	CHECK(counter("closes") == 1);
	close(fd);
	ctl("stuck 0");
}

static int put_file(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY), ok = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text);

	close(fd);
	return ok;
}

/* 9: only root of the initial user namespace starts a host program; for anyone else the handler declines and no other takes this file. */
static void who_may_run(void)
{
	enum { ROOT, USER, NS_ROOT };
	int who, st, e;

	for (who = ROOT; who <= NS_ROOT; who++) {
		pid_t c;

		ctl("reset");
		c = fork();
		if (c == 0) {
			char *argv[] = { "prog", NULL };

			if (who == USER && setresuid(1000, 1000, 1000))
				_exit(100);
			if (who == NS_ROOT && (unshare(CLONE_NEWUSER) || !put_file("/proc/self/uid_map", "0 0 1") || geteuid() != 0))
				_exit(101);
			execv("/mnt/prog", argv);
			e = errno;
			_exit(e);
		}
		CHECK(waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == (who == ROOT ? 0 : ENOEXEC));
		CHECK(counter("starts") == (who == ROOT));
	}
}

int main(void)
{
	static const struct { const char *name; void (*fn)(void); } all[] = {
		{ "append_stat_race", append_stat_race }, { "gathered_writes", gathered_writes }, { "partial_page", partial_page },
		{ "mmap_write", mmap_write }, { "fsync_reaches_host", fsync_reaches_host }, { "busy_host", busy_host },
		{ "dirty_name_changes", dirty_name_changes }, { "stuck_loader", stuck_loader }, { "who_may_run", who_may_run },
	};
	unsigned int i;
	int total = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	mount("proc", "/proc", "proc", 0, NULL);
	if (mount("none", "/mnt", "innerhostfs", 0, "write")) {
		printf("FAIL mount %d\n", errno);
		reboot(RB_POWER_OFF);
	}
	for (i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		fails = 0;
		scenario = all[i].name;
		alarm(0);
		all[i].fn();
		printf("RESULT %s %s\n", scenario, fails ? "FAIL" : "PASS");
		total += fails;
	}
	printf("DONE %d\n", total);
	sync();
	reboot(RB_POWER_OFF);
	return 0;
}
