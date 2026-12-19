/* PID 1 of the QEMU run in tests/virtgpu_lazy_qemu.sh: exercises the guest virtio-gpu driver's lazy backing (kernel/drivers/gpu/drm/virtio/virtgpu_object.c) against QEMU's virtio-gpu,
 * which refuses a transfer for a resource without backing and a second ATTACH_BACKING for one that has it (both are DRM "response 0x1200" errors in the guest's log), and with lockdep, atomic-sleep
 * and page poisoning on.  The kernel under test treats every non-dumb resource as lazy (the 2D resources QEMU's non-GL device can create stand in for virgl ones: same driver code).
 * Prints one line per check, "RESULT pass" / "RESULT fail" last, then powers off. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <unistd.h>
#include <linux/reboot.h>
#include <libdrm/drm.h>
#include <libdrm/virtgpu_drm.h>
#include <sys/stat.h>

#define W 2048
#define H 2048
#define RES_BYTES (W * H * 4)
static int fd, failures;

#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static long meminfo_kb(const char *key)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char l[256];
	long v = -1;

	while (f && fgets(l, sizeof(l), f))
		if (!strncmp(l, key, strlen(key))) {
			v = atol(l + strlen(key));
			break;
		}
	if (f)
		fclose(f);
	return v;
}

static uint32_t res_create_dims(uint32_t w, uint32_t h)
{
	struct drm_virtgpu_resource_create rc = { .target = 2, .format = 1, .bind = 0, .width = w, .height = h, .depth = 1, .array_size = 1, .size = w * h * 4 };

	if (ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &rc))
		return 0;
	return rc.bo_handle;
}

static uint32_t res_create(void) { return res_create_dims(W, H); }

static int xfer(uint32_t h)
{
	struct drm_virtgpu_3d_transfer_to_host t = { .bo_handle = h, .box = { .w = W, .h = H, .d = 1 } };
	struct drm_virtgpu_3d_wait w = { .handle = h };
	int r = ioctl(fd, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &t);

	(void)ioctl(fd, DRM_IOCTL_VIRTGPU_WAIT, &w);
	return r;
}

static void *map_bo(uint32_t h)
{
	struct drm_virtgpu_map m = { .handle = h };

	if (ioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &m))
		return MAP_FAILED;
	return mmap(NULL, RES_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
}

static void close_bo(uint32_t h)
{
	struct drm_gem_close c = { .handle = h };

	ioctl(fd, DRM_IOCTL_GEM_CLOSE, &c);
}

/* Unevictable is where shmem GEM pages show: the guest's pinned virtio-gpu memory */
static long unev(void) { return meminfo_kb("Unevictable:"); }

struct race { uint32_t h; int mode; };
static void *racer(void *p)
{
	struct race *r = p;

	if (r->mode == 0) {
		xfer(r->h);
	} else {
		void *m = map_bo(r->h);

		if (m != MAP_FAILED) {
			((volatile char *)m)[4096] = 1;
			munmap(m, RES_BYTES);
		}
	}
	return NULL;
}

int main(void)
{
	long base, after_create, after_xfer, after_map = 0, after_prime;
	uint32_t h[16];
	int i;

	mkdir("/proc", 0555);
	mkdir("/dev", 0755);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	fd = open("/dev/dri/card0", O_RDWR);
	CHECK(fd >= 0, "open card0: %s", strerror(errno));
	if (fd < 0)
		goto out;

	/* 1. creating resources takes no guest memory: 8 x 16 MiB */
	base = unev();
	for (i = 0; i < 8; i++) {
		h[i] = res_create();
		CHECK(h[i] != 0, "create %d: %s", i, strerror(errno));
	}
	after_create = unev();
	printf("INFO unevictable base=%ld KiB after 8 creates=%ld KiB (8 x %d KiB created)\n", base, after_create, RES_BYTES / 1024);
	CHECK(after_create - base < 4096, "create pinned %ld KiB", after_create - base);

	/* 2. the transfer ioctl backs the resource first: QEMU would answer ERR for a transfer without backing; 16 MiB of pages appear */
	CHECK(xfer(h[0]) == 0, "transfer: %s", strerror(errno));
	after_xfer = unev();
	printf("INFO after transfer of one: %ld KiB\n", after_xfer);
	CHECK(after_xfer - after_create >= RES_BYTES / 1024 - 512 && after_xfer - after_create <= RES_BYTES / 1024 + 4096, "transfer pinned %ld KiB", after_xfer - after_create);
	CHECK(xfer(h[0]) == 0, "second transfer: %s", strerror(errno));	/* backed already: no second ATTACH_BACKING (QEMU refuses one) */
	CHECK(unev() == after_xfer, "second transfer changed the pinned memory");

	/* 3. mmap backs it too (no transfer at all), and the pages are usable */
	{
		void *m = map_bo(h[1]);

		CHECK(m != MAP_FAILED, "mmap: %s", strerror(errno));
		if (m != MAP_FAILED) {
			memset(m, 0x5a, RES_BYTES);
			after_map = unev();
			printf("INFO after mmap+touch of another: %ld KiB\n", after_map);
			CHECK(after_map - after_xfer >= RES_BYTES / 1024 - 512, "mmap pinned %ld KiB", after_map - after_xfer);
			CHECK(((unsigned char *)m)[RES_BYTES - 1] == 0x5a, "mapped pages lost data");
			munmap(m, RES_BYTES);
		}
		CHECK(xfer(h[1]) == 0, "transfer after mmap: %s", strerror(errno));	/* mmap attached; the transfer must not attach again */
	}

	/* 4. a dma-buf export and its mmap (drm_gem_prime_mmap -> the object's mmap hook) */
	{
		struct drm_prime_handle p = { .handle = h[2], .flags = DRM_CLOEXEC | DRM_RDWR };
		void *m;

		CHECK(ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &p) == 0, "prime export: %s", strerror(errno));
		after_prime = unev();
		CHECK(after_prime == after_map || after_prime - after_map < 4096, "export alone pinned %ld KiB", after_prime - after_map);	/* an export is not a use of the pages */
		m = p.fd >= 0 ? mmap(NULL, RES_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, p.fd, 0) : MAP_FAILED;
		CHECK(m != MAP_FAILED, "dma-buf mmap: %s", strerror(errno));
		if (m != MAP_FAILED) {
			((volatile char *)m)[8192] = 7;
			CHECK(unev() - after_prime >= RES_BYTES / 1024 - 512, "dma-buf mmap did not back the object");
			munmap(m, RES_BYTES);
		}
		if (p.fd >= 0)
			close(p.fd);
		CHECK(xfer(h[2]) == 0, "transfer after dma-buf mmap: %s", strerror(errno));
	}

	/* 5. free without ever backing, and after backing */
	close_bo(h[3]);
	close_bo(h[0]);
	close_bo(h[1]);
	close_bo(h[2]);

	/* 6. many threads race the first use of the same resource: exactly one ATTACH_BACKING (QEMU refuses a second one and the driver logs it) */
	for (i = 4; i < 8; i++) {
		pthread_t t[8];
		struct race r[8];
		int k;

		for (k = 0; k < 8; k++) {
			r[k].h = h[i];
			r[k].mode = (i & 1) ? k & 1 : 0;
			pthread_create(&t[k], NULL, racer, &r[k]);
		}
		for (k = 0; k < 8; k++)
			pthread_join(t[k], NULL);
		CHECK(xfer(h[i]) == 0, "transfer after race %d: %s", i, strerror(errno));
	}
	for (i = 4; i < 8; i++)
		close_bo(h[i]);

	/* 7. create and free lazily, 2000 times (small ones: QEMU's virtio-gpu caps the host memory of live 2D resources, and a close is only answered when QEMU has processed the unref): nothing is pinned, nothing leaks */
	{
		long before = unev();

		for (i = 0; i < 2000; i++) {
			uint32_t x = res_create_dims(64, 64);

			CHECK(x != 0, "create loop %d", i);
			if (!x)
				break;
			close_bo(x);
		}
		usleep(300000);
		CHECK(unev() - before < 2048, "lazy create/free left %ld KiB pinned", unev() - before);
	}
	sleep(1);
	CHECK(unev() - base < 4096, "all resources closed, %ld KiB still pinned", unev() - base);

out:
	{	/* the guest's log: any DRM response error (QEMU refusing a transfer or a double attach), warning, lockdep or poison report fails the run */
		int k = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
		char l[1024];
		int bad = 0;

		ssize_t n;

		while (k >= 0 && (n = read(k, l, sizeof(l) - 1)) > 0) {
			l[n] = 0;
			if (strstr(l, "response 0x12") || strstr(l, "cut here") || strstr(l, "WARNING: CPU") || strstr(l, "BUG:") || strstr(l, "possible circular") ||
			    strstr(l, "inconsistent lock") || strstr(l, "Poison") || strstr(l, "no backing") || strstr(l, "Call Trace")) {
				bad++;
				printf("KMSG %s", strchr(l, ';') ? strchr(l, ';') + 1 : l);
			}
			if (strstr(l, "ps5: vgpu"))
				printf("KMSG %s", strchr(l, ';') ? strchr(l, ';') + 1 : l);
		}
		CHECK(bad == 0, "%d bad kernel messages", bad);
	}
	printf("RESULT %s (%d failures)\n", failures ? "fail" : "pass", failures);
	fflush(stdout);
	sync();
	reboot(LINUX_REBOOT_CMD_POWER_OFF);
	return 0;
}
