/* Guest-kernel checks of the virtio-gpu guest-page allocator (kernel/drivers/gpu/drm/virtio/virtgpu_gtt.c), raw DRM ioctls on the render node.
 *
 *   tb-gk-blob [--mib N]
 *
 * 1. venus-gate: a client whose GET_CAPS for the Venus capset does not cover use_guest_vram (156 bytes) gets no Venus context (EINVAL); one that asks for
 *    160 bytes does.
 * 2. cpu-touch: a Venus guest-page blob (HOST3D, blob_id 0, mappable) of N MiB is mapped and every 4 KiB page written.  The guest's free pages must not grow
 *    while the blob lives (a page the fault path frees under the GPU shows up as free memory), and the blob's contents must survive 4x its size of other
 *    memory being allocated and written.
 * 3. reuse-zero: small blobs (64 KiB, cut from shared 2 MiB blocks inside the driver) are created, checked to read as zeros, filled and freed, 256 times over:
 *    a piece reused after a free must never show the previous buffer's contents.
 * 4. memcg: a Venus guest-page blob of N MiB (never touched by the CPU) is charged to the creating process's memory cgroup: its memory.current grows by at
 *    least 90 % of N while the blob lives and falls back within 2 s of closing it (systemd-oomd and cgroup limits see GPU memory).
 * 5. churn-cost: 16 threads, each with its own Venus context, keep 32 MiB of guest-page blobs (4 KiB .. 4 MiB, log-uniform) live and free a random one to
 *    make room, for 20 s (the R8 mix, raw ioctls).  The guest CPU one CREATE_BLOB costs (the thread's CPU time across the call: allocating, clearing and
 *    describing the pages; not the wait for the device) must stay under 200 us on average; the wall time is reported beside it.
 * One JSON object per check on stdout; exit 0 when all pass. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/virtgpu_drm.h>

#define VENUS_CAPSET 4

static long vmstat(const char *key)
{
    char name[64];
    long v, found = -1;
    FILE *f = fopen("/proc/vmstat", "r");

    if (!f)
        return -1;
    while (fscanf(f, "%63s %ld", name, &v) == 2)
        if (!strcmp(name, key)) {
            found = v;
            break;
        }
    fclose(f);
    return found;
}

static int open_venus(uint32_t caps_bytes)
{
    uint8_t caps[256];
    struct drm_virtgpu_get_caps gc = { .cap_set_id = VENUS_CAPSET, .cap_set_ver = 0, .addr = (uintptr_t)caps, .size = caps_bytes };
    struct drm_virtgpu_context_set_param p = { .param = VIRTGPU_CONTEXT_PARAM_CAPSET_ID, .value = VENUS_CAPSET };
    struct drm_virtgpu_context_init ci = { .num_params = 1, .ctx_set_params = (uintptr_t)&p };
    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC), e;

    if (fd < 0)
        return -errno;
    if (ioctl(fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &gc) || ioctl(fd, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &ci)) {
        e = errno;
        close(fd);
        return -e;
    }
    return fd;
}

static int venus_gate(void)
{
    int narrow = open_venus(156), wide = open_venus(160);
    int ok = narrow == -EINVAL && wide >= 0;

    printf("{\"check\":\"venus-gate\",\"narrow\":%d,\"wide\":%d,\"pass\":%s}\n", narrow < 0 ? narrow : 0, wide < 0 ? wide : 0, ok ? "true" : "false");
    if (narrow >= 0)
        close(narrow);
    if (wide >= 0)
        close(wide);
    return ok;
}

static int cpu_touch(uint64_t mib)
{
    uint64_t bytes = mib << 20, i, words = bytes / 8, bad = 0;
    struct drm_virtgpu_resource_create_blob cb = { .blob_mem = VIRTGPU_BLOB_MEM_HOST3D, .blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE, .size = bytes };
    struct drm_virtgpu_map map = { 0 };
    struct drm_gem_close gclose = { 0 };
    long free0, free1, free2, page = sysconf(_SC_PAGESIZE);
    uint64_t *v;
    char *hog;
    int fd = open_venus(160), ok;

    if (fd < 0) {
        printf("{\"check\":\"cpu-touch\",\"error\":\"venus context %d\",\"pass\":false}\n", fd);
        return 0;
    }
    if (ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb)) {
        printf("{\"check\":\"cpu-touch\",\"error\":\"create blob %d\",\"pass\":false}\n", -errno);
        close(fd);
        return 0;
    }
    map.handle = cb.bo_handle;
    if (ioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &map)) {
        printf("{\"check\":\"cpu-touch\",\"error\":\"map %d\",\"pass\":false}\n", -errno);
        close(fd);
        return 0;
    }
    v = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
    if (v == MAP_FAILED) {
        printf("{\"check\":\"cpu-touch\",\"error\":\"mmap %d\",\"pass\":false}\n", -errno);
        close(fd);
        return 0;
    }
    free0 = vmstat("nr_free_pages");
    for (i = 0; i < words; i++)
        v[i] = i * 0x9e3779b97f4a7c15ull;
    free1 = vmstat("nr_free_pages");

    /* other memory: anything freed under the blob gets reused and overwritten */
    hog = mmap(NULL, bytes * 4, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hog != MAP_FAILED) {
        for (i = 0; i < bytes * 4; i += page)
            hog[i] = 0x5a;
        munmap(hog, bytes * 4);
    }
    for (i = 0; i < words; i++)
        bad += v[i] != i * 0x9e3779b97f4a7c15ull;
    free2 = vmstat("nr_free_pages");

    /* Deciding: the contents survived other memory being reused.  Also, touching mapped GPU pages must not return them to the page allocator: the bug freed
     * nearly the whole blob; unrelated churn elsewhere in the guest stays well under half of it. */
    ok = !bad && free1 - free0 < (long)(bytes / 2 / page);
    printf("{\"check\":\"cpu-touch\",\"mib\":%" PRIu64 ",\"free_before\":%ld,\"free_after_touch\":%ld,\"free_after_hog\":%ld,\"bad_words\":%" PRIu64 ",\"pass\":%s}\n",
           mib, free0, free1, free2, bad, ok ? "true" : "false");
    munmap(v, bytes);
    gclose.handle = cb.bo_handle;
    ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gclose);
    close(fd);
    return ok;
}

static int reuse_zero(void)
{
    const uint64_t bytes = 64 << 10;
    uint64_t dirty = 0, i, n;
    int fd = open_venus(160), errs = 0;

    if (fd < 0) {
        printf("{\"check\":\"reuse-zero\",\"error\":\"venus context %d\",\"pass\":false}\n", fd);
        return 0;
    }
    for (n = 0; n < 256; n++) {
        struct drm_virtgpu_resource_create_blob cb = { .blob_mem = VIRTGPU_BLOB_MEM_HOST3D, .blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE, .size = bytes };
        struct drm_virtgpu_map map = { 0 };
        struct drm_gem_close gclose = { 0 };
        uint8_t *p;

        if (ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb)) {
            errs++;
            continue;
        }
        map.handle = cb.bo_handle;
        p = ioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &map) ? MAP_FAILED : mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
        if (p == MAP_FAILED) {
            errs++;
        } else {
            for (i = 0; i < bytes; i++)
                dirty += p[i] != 0;
            memset(p, 0xa5, bytes);
            munmap(p, bytes);
        }
        gclose.handle = cb.bo_handle;
        ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gclose);
    }
    close(fd);
    printf("{\"check\":\"reuse-zero\",\"blobs\":256,\"errors\":%d,\"dirty_bytes\":%" PRIu64 ",\"pass\":%s}\n", errs, dirty, !errs && !dirty ? "true" : "false");
    return !errs && !dirty;
}

/* memory.current of this process's cgroup (v2), in bytes; -1 if there is none. */
static long long memcg_current(void)
{
    char line[512], path[600];
    long long v = -1;
    FILE *f = fopen("/proc/self/cgroup", "r");

    path[0] = 0;
    while (f && fgets(line, sizeof(line), f))
        if (!strncmp(line, "0::", 3)) {
            line[strcspn(line, "\n")] = 0;
            snprintf(path, sizeof(path), "/sys/fs/cgroup%s/memory.current", line + 3);
        }
    if (f)
        fclose(f);
    f = path[0] ? fopen(path, "r") : NULL;
    if (f) {
        if (fscanf(f, "%lld", &v) != 1)
            v = -1;
        fclose(f);
    }
    return v;
}

static int memcg(uint64_t mib)
{
    const long long bytes = (long long)(mib << 20);
    struct drm_virtgpu_resource_create_blob cb = { .blob_mem = VIRTGPU_BLOB_MEM_HOST3D, .blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE, .size = bytes };
    struct drm_gem_close gclose = { 0 };
    long long before = memcg_current(), live, after = -1;
    int fd = open_venus(160), ok, i;

    if (before < 0 || fd < 0) {
        printf("{\"check\":\"memcg\",\"error\":\"%s\",\"pass\":false}\n", before < 0 ? "no memory.current for this process's cgroup" : "no venus context");
        if (fd >= 0)
            close(fd);
        return 0;
    }
    if (ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb)) {
        printf("{\"check\":\"memcg\",\"error\":\"create blob %d\",\"pass\":false}\n", -errno);
        close(fd);
        return 0;
    }
    live = memcg_current();
    gclose.handle = cb.bo_handle;
    ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gclose);
    /* the pages stay charged until the device proves it no longer maps them */
    for (i = 0; i < 20; i++) {
        after = memcg_current();
        if (after - before < bytes / 10)
            break;
        usleep(100000);
    }
    close(fd);
    ok = live - before >= bytes * 9 / 10 && after - before < bytes / 10;
    printf("{\"check\":\"memcg\",\"mib\":%" PRIu64 ",\"before\":%lld,\"live\":%lld,\"after_close\":%lld,\"pass\":%s}\n", mib, before, live, after,
           ok ? "true" : "false");
    return ok;
}

#define CHURN_THREADS 16
#define CHURN_LIVE (32ull << 20)
#define CHURN_SECONDS 20
#define CHURN_MAX 512

struct churn { uint64_t creates, errors, create_ns, max_ns, cpu_ns; };

static uint64_t clock_ns(clockid_t id)
{
    struct timespec t;

    clock_gettime(id, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec;
}

static uint64_t now_ns(void)
{
    return clock_ns(CLOCK_MONOTONIC);
}

static void *churn_thread(void *arg)
{
    struct churn *c = arg;
    struct { uint32_t handle; uint64_t bytes; } live[CHURN_MAX];
    unsigned seed = (unsigned)(uintptr_t)arg, n = 0;
    uint64_t held = 0, end = now_ns() + CHURN_SECONDS * 1000000000ull;
    int fd = open_venus(160);

    if (fd < 0) {
        c->errors++;
        return NULL;
    }
    while (now_ns() < end) {
        unsigned r = (unsigned)rand_r(&seed) % 10000;
        uint64_t bytes = ((4096ull << r / 1000) * (1000 + r % 1000) / 1000) & ~4095ull, t0, c0, dt;	/* 4 KiB .. 4 MiB, nearly log-uniform */
        struct drm_virtgpu_resource_create_blob cb = { .blob_mem = VIRTGPU_BLOB_MEM_HOST3D, .blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE, .size = bytes };

        while (n && (held + bytes > CHURN_LIVE || n == CHURN_MAX)) {
            unsigned i = (unsigned)rand_r(&seed) % n;
            struct drm_gem_close gclose = { .handle = live[i].handle };

            ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gclose);
            held -= live[i].bytes;
            live[i] = live[--n];
        }
        c0 = clock_ns(CLOCK_THREAD_CPUTIME_ID);
        t0 = now_ns();
        if (ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb)) {
            c->errors++;
            usleep(10000);
            continue;
        }
        dt = now_ns() - t0;
        c->cpu_ns += clock_ns(CLOCK_THREAD_CPUTIME_ID) - c0;
        c->creates++;
        c->create_ns += dt;
        if (dt > c->max_ns)
            c->max_ns = dt;
        live[n].handle = cb.bo_handle;
        live[n++].bytes = bytes;
        held += bytes;
    }
    close(fd);			/* closes the rest */
    return NULL;
}

static int churn_cost(void)
{
    static struct churn c[CHURN_THREADS];
    pthread_t t[CHURN_THREADS];
    uint64_t creates = 0, errors = 0, ns = 0, max_ns = 0, cpu_ns = 0;
    int i, ok;

    for (i = 0; i < CHURN_THREADS; i++)
        pthread_create(&t[i], NULL, churn_thread, &c[i]);
    for (i = 0; i < CHURN_THREADS; i++) {
        pthread_join(t[i], NULL);
        creates += c[i].creates;
        errors += c[i].errors;
        ns += c[i].create_ns;
        cpu_ns += c[i].cpu_ns;
        if (c[i].max_ns > max_ns)
            max_ns = c[i].max_ns;
    }
    ok = creates && !errors && cpu_ns / creates < 200000;
    printf("{\"check\":\"churn-cost\",\"threads\":%d,\"seconds\":%d,\"creates\":%" PRIu64 ",\"errors\":%" PRIu64 ",\"creates_per_s\":%" PRIu64
           ",\"create_cpu_mean_us\":%" PRIu64 ",\"create_mean_us\":%" PRIu64 ",\"create_max_us\":%" PRIu64 ",\"pass\":%s}\n", CHURN_THREADS, CHURN_SECONDS,
           creates, errors, creates / CHURN_SECONDS, creates ? cpu_ns / creates / 1000 : 0, creates ? ns / creates / 1000 : 0, max_ns / 1000, ok ? "true" : "false");
    return ok;
}

int main(int argc, char **argv)
{
    uint64_t mib = 64;
    int ok;

    if (argc == 3 && !strcmp(argv[1], "--mib"))
        mib = strtoull(argv[2], NULL, 0);
    ok = venus_gate();
    ok &= cpu_touch(mib);
    ok &= reuse_zero();
    ok &= memcg(mib);
    ok &= churn_cost();
    return ok ? 0 : 1;
}
