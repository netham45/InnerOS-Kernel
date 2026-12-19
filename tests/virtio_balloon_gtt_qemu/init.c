/* PID 1 of tests/virtio_balloon_gtt_qemu.sh: a guest whose RAM is mostly anonymous memory with swap behind it, so a balloon inflation can only succeed by reclaiming (swapping).
 *
 *   1. swap on /dev/vda (a raw file on the host), a hog of HOG_MB MiB of patterned anonymous memory;
 *   2. "READY", then one "STAT" line a second: MemTotal, MemFree, MemAvailable, SwapFree (kB) and the balloon's own view (the host drives the balloon over QMP);
 *   3. on "END" from the host: the hog's pattern must be intact, the kernel log must hold no OOM kill, WARNING, BUG, lockdep or poison report; "RESULT pass|fail".
 * The host (drive.py) judges the numbers; this file judges what only the guest can see (data, kernel log). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef HOG_MB
#define HOG_MB 640
#endif

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static long meminfo_kb(const char *key)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char line[256];
	long v = -1;
	size_t n = strlen(key);

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (!strncmp(line, key, n) && line[n] == ':') {
			v = strtol(line + n + 1, NULL, 10);
			break;
		}
	fclose(f);
	return v;
}

static int mkswap(const char *dev)
{
	int fd = open(dev, O_RDWR);
	uint64_t bytes = 0;
	unsigned char page[4096];
	uint32_t *w = (uint32_t *)page;

	if (fd < 0 || ioctl(fd, BLKGETSIZE64, &bytes))
		return -1;
	memset(page, 0, sizeof(page));
	w[1024 / 4 + 0] = 1;				/* version */
	w[1024 / 4 + 1] = (uint32_t)(bytes / 4096 - 1);	/* last_page */
	memcpy(page + 4096 - 10, "SWAPSPACE2", 10);
	if (pwrite(fd, page, sizeof(page), 0) != sizeof(page))
		return -1;
	fsync(fd);
	close(fd);
	return 0;
}

static void *stat_thread(void *arg)
{
	long t = 0;

	(void)arg;
	for (;; t++) {
		printf("STAT t=%ld MemTotal=%ld MemFree=%ld MemAvailable=%ld SwapFree=%ld SwapTotal=%ld\n", t, meminfo_kb("MemTotal"), meminfo_kb("MemFree"),
		       meminfo_kb("MemAvailable"), meminfo_kb("SwapFree"), meminfo_kb("SwapTotal"));
		fflush(stdout);
		sleep(1);
	}
	return NULL;
}

static int bad_kmsg(void)
{
	static const char *bad[] = {"Out of memory", "oom-kill", "Killed process", "WARNING: CPU", "WARNING: possible", "BUG:", "Oops", "inconsistent lock state", "possible circular", "Bad page",
				    "kernel BUG", "Call Trace", "page allocation failure"};
	int k = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	char line[1024];
	int n = 0;
	ssize_t r;

	if (k < 0)
		return 0;
	while ((r = read(k, line, sizeof(line) - 1)) > 0) {
		line[r] = 0;
		for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++)
			if (strstr(line, bad[i])) {
				if (n < 12)
					printf("KMSG %s", line);
				n++;
				break;
			}
	}
	close(k);
	return n;
}

static int gtt_banner(void)
{
	int k = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	char line[1024];
	int found = 0;
	ssize_t r;

	if (k < 0)
		return 0;
	while ((r = read(k, line, sizeof(line) - 1)) > 0) {
		line[r] = 0;
		if (strstr(line, "GTT mode"))
			found = 1;
	}
	close(k);
	return found;
}

int main(void)
{
	size_t bytes = (size_t)HOG_MB << 20, i;
	unsigned char *hog;
	pthread_t th;
	char cmd[64];
	long bad = 0;

	mkdir("/proc", 0555);
	mkdir("/sys", 0555);
	mkdir("/dev", 0755);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	setvbuf(stdout, NULL, _IOLBF, 0);
	CHECK(!mkswap("/dev/vda"), "mkswap: %s", strerror(errno));
	CHECK(!syscall(SYS_swapon, "/dev/vda", 0), "swapon: %s", strerror(errno));
	hog = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(hog != MAP_FAILED, "hog mmap");
	if (hog == MAP_FAILED)
		goto out;
	for (i = 0; i < bytes; i += 4096) {
		hog[i] = (unsigned char)(i >> 12);
		hog[i + 4095] = (unsigned char)(~(i >> 12));
	}
	printf("INFO gtt_banner=%d\n", gtt_banner());
	printf("READY hog=%d MiB\n", HOG_MB);
	pthread_create(&th, NULL, stat_thread, NULL);
	for (;;) {
		if (!fgets(cmd, sizeof(cmd), stdin)) {
			sleep(1);
			continue;
		}
		if (!strncmp(cmd, "END", 3))
			break;
	}
	for (i = 0; i < bytes; i += 4096)
		if (hog[i] != (unsigned char)(i >> 12) || hog[i + 4095] != (unsigned char)(~(i >> 12)))
			bad++;
	CHECK(bad == 0, "%ld hog pages lost their data", bad);
	CHECK(bad_kmsg() == 0, "kernel log has OOM / warning / lockdep / poison lines");
out:
	printf("RESULT %s (%d failures)\n", failures ? "fail" : "pass", failures);
	fflush(stdout);
	sync();
	reboot(RB_POWER_OFF);
	for (;;)
		pause();
}
