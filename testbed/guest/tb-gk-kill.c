/* Guest-kernel check: a process killed while it waits for the device's answer to a synchronous command (virtio_gpu_cmd_sync) dies at once, and the
 * command's pages and id are not lost when the answer comes after it (kernel/drivers/gpu/drm/virtio/virtgpu_vq.c, virtgpu_gtt.c vgtt_create_late).
 *
 *   tb-gk-kill DIR [--mib N]
 *
 * With the render server stopped by the test bed (DIR/stop-gpud asked for, DIR/gpud-stopped once done), a child creates an N MiB Venus guest-page blob
 * (CREATE_BLOB waits for the server) and is sent SIGKILL 1 s later.  Measured: how long the killed child takes to be reaped (the server stays stopped
 * for 15 s more).  Then the server is resumed (DIR/cont-gpud, DIR/gpud-continued) and the blob the device made for the dead child must come back:
 * MemFree within 5 s returns to within N/4 of its value before the create, while the DRM file (which the child shared) is still open.  One JSON object on
 * stdout; exit 0 when both hold. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/virtgpu_drm.h>

#define VENUS_CAPSET 4

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static long mem_free_kb(void)
{
    char line[256];
    long v = -1;
    FILE *f = fopen("/proc/meminfo", "r");

    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "MemFree: %ld kB", &v) == 1)
            break;
    fclose(f);
    return v;
}

/* ask the test bed for NAME and wait for its acknowledgement ACK (60 s) */
static int ask(const char *dir, const char *name, const char *ack)
{
    char path[512];
    struct stat s;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    close(open(path, O_CREAT | O_WRONLY, 0644));
    snprintf(path, sizeof(path), "%s/%s", dir, ack);
    for (int i = 0; i < 600; i++) {
        if (!stat(path, &s))
            return 0;
        usleep(100000);
    }
    return -1;
}

int main(int argc, char **argv)
{
    uint64_t mib = 256;
    if (argc < 2) {
        fprintf(stderr, "usage: %s DIR [--mib N]\n", argv[0]);
        return 2;
    }
    const char *dir = argv[1];
    for (int i = 2; i < argc; i++)
        if (!strcmp(argv[i], "--mib") && i + 1 < argc)
            mib = strtoull(argv[++i], NULL, 0);

    uint8_t caps[256];
    struct drm_virtgpu_get_caps gc = { .cap_set_id = VENUS_CAPSET, .addr = (uintptr_t)caps, .size = 160 };
    struct drm_virtgpu_context_set_param p = { .param = VIRTGPU_CONTEXT_PARAM_CAPSET_ID, .value = VENUS_CAPSET };
    struct drm_virtgpu_context_init ci = { .num_params = 1, .ctx_set_params = (uintptr_t)&p };
    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (fd < 0 || ioctl(fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &gc) || ioctl(fd, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &ci)) {
        printf("{\"check\":\"killed-wait\",\"error\":\"venus context %d\",\"pass\":false}\n", -errno);
        return 1;
    }
    long free0 = mem_free_kb();
    if (ask(dir, "stop-gpud", "gpud-stopped")) {
        printf("{\"check\":\"killed-wait\",\"error\":\"the server was not stopped\",\"pass\":false}\n");
        return 1;
    }
    pid_t child = fork();
    if (child == 0) {
        struct drm_virtgpu_resource_create_blob cb = { .blob_mem = VIRTGPU_BLOB_MEM_HOST3D, .blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE,
                                                      .size = mib << 20 };
        ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb);
        _exit(0);
    }
    sleep(1);
    double t_kill = now();
    kill(child, SIGKILL);
    double reaped_s = -1;
    for (;;) {
        int st;
        pid_t r = waitpid(child, &st, WNOHANG);
        if (r == child) {
            reaped_s = now() - t_kill;
            break;
        }
        if (now() - t_kill > 15)
            break;
        usleep(10000);
    }
    long free_stopped = mem_free_kb();
    if (ask(dir, "cont-gpud", "gpud-continued")) {
        printf("{\"check\":\"killed-wait\",\"error\":\"the server was not resumed\",\"pass\":false}\n");
        return 1;
    }
    if (reaped_s < 0) {
        int st;
        waitpid(child, &st, 0);
        reaped_s = now() - t_kill;
    }
    long free1 = mem_free_kb();
    for (int i = 0; i < 50 && free0 - free1 > (long)(mib << 10) / 4; i++) {
        usleep(100000);
        free1 = mem_free_kb();
    }
    close(fd);
    int ok = reaped_s < 2 && free0 - free1 <= (long)(mib << 10) / 4;
    printf("{\"check\":\"killed-wait\",\"mib\":%" PRIu64 ",\"reaped_s\":%.3f,\"mem_free_kb_before\":%ld,\"while_stopped\":%ld,\"after\":%ld,\"pass\":%s}\n",
           mib, reaped_s, free0, free_stopped, free1, ok ? "true" : "false");
    return ok ? 0 : 3;
}
