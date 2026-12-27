/*
 * gpu_probe.c - Linux guest fixture for the core's virtio-gpu device: drives the virtio-gpu DRM uAPI of /dev/dri/renderD* directly (no libdrm).  Static x86-64.
 * One JSON line per run: {"fixture":"gpu_probe","mode":...,...,"ok":true|false,"failed":[...]}; exit status 0 iff ok.  The server behind the device is
 * fixtures/vtest_peer.c (blob patterns and script commands: gpu_proto.h).
 *
 *   gpu_probe caps [--expect-file F | --expect-hex HEX | --expect-builtin]     GETPARAMs (3D_FEATURES, CAPSET_QUERY_FIX, RESOURCE_BLOB, HOST_VISIBLE, CROSS_DEVICE, CONTEXT_INIT,
 *                                                           SUPPORTED_CAPSET_IDs) and GET_CAPS(4): the bytes must equal the peer's capset
 *   gpu_probe ctx N                       N x (open, CONTEXT_INIT capset 4 + rings, close)
 *   gpu_probe ctxfail BOUND_MS [ERRNO]    one CONTEXT_INIT that must FAIL (errno ENODEV default; ENOSPC; ETIMEDOUT) within BOUND_MS
 *   gpu_probe ctxtry BOUND_MS             one CONTEXT_INIT, outcome recorded either way, ok iff it ended within BOUND_MS
 *   gpu_probe quota MAX                   contexts up to the limit: MAX work, the next one fails with ENOSPC; after closing all a new one works again
 *   gpu_probe blob SIZE COUNT             HOST3D blobs (MAPPABLE|SHAREABLE): create, MAP, mmap, pattern A from the peer, write B, EXECBUFFER(BLOBCHECK) with a ring
 *                                         fence (out fence fd) and the blob as bo handle, wait, pattern C from the peer, VIRTGPU_WAIT, unmap, close
 *   gpu_probe many N                      N small blobs alive at once (create, map, mmap, check, then unmap and close all)
 *   gpu_probe fence RINGS N               N fenced EXECBUFFERs per ring with out fences and staggered delays: per-ring completion in submit order
 *   gpu_probe syncobj                     an EXECBUFFER with an out syncobj, DRM_IOCTL_SYNCOBJ_WAIT
 *   gpu_probe exec                        PROT_EXEC on a blob mapping -> EPERM; mprotect(+X) of an RW mapping -> EACCES (patch L2)
 *   gpu_probe hot KIND                    KIND = idle | fence | blob | inflight.  Sets the situation up, prints {"event":"ready"} and waits for the peer to be killed
 *                                         (the controller creates /tmp/gp.go with `gpu_probe go`; fence: also ends when the fence signals), then records what
 *                                         the old context does: its ioctls, the fence, the stale mapping, unmap, and a new CONTEXT_INIT
 *   gpu_probe go                          creates /tmp/gp.go
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "gpu_proto.h"

typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
typedef uint8_t u8;

/* ---- the uAPI (drm/virtgpu_drm.h, drm/drm.h, linux/sync_file.h of the kernel the core carries) ----------------------------------------------------------- */
#define DRM_COMMAND_BASE 0x40
#define VGP_IOWR(n, t) _IOWR('d', DRM_COMMAND_BASE + (n), t)

struct drm_virtgpu_map { u64 offset; u32 handle; u32 pad; };
struct drm_virtgpu_execbuffer {
    u32 flags, size;
    u64 command, bo_handles;
    u32 num_bo_handles;
    s32 fence_fd;
    u32 ring_idx, syncobj_stride, num_in_syncobjs, num_out_syncobjs;
    u64 in_syncobjs, out_syncobjs;
};
struct drm_virtgpu_execbuffer_syncobj { u32 handle, flags; u64 point; };
struct drm_virtgpu_getparam { u64 param, value; };
struct drm_virtgpu_3d_wait { u32 handle, flags; };
struct drm_virtgpu_get_caps { u32 cap_set_id, cap_set_ver; u64 addr; u32 size, pad; };
struct drm_virtgpu_resource_create_blob {
    u32 blob_mem, blob_flags, bo_handle, res_handle;
    u64 size;
    u32 pad, cmd_size;
    u64 cmd, blob_id;
};
struct drm_virtgpu_context_set_param { u64 param, value; };
struct drm_virtgpu_context_init { u32 num_params, pad; u64 ctx_set_params; };
struct drm_gem_close { u32 handle, pad; };
struct drm_syncobj_create { u32 handle, flags; };
struct drm_syncobj_destroy { u32 handle, pad; };
struct drm_syncobj_wait { u64 handles; int64_t timeout_nsec; u32 count_handles, flags, first_signaled, pad; u64 deadline_nsec; };
struct sync_file_info { char name[32]; s32 status; u32 flags, num_fences, pad; u64 sync_fence_info; };

#define DRM_IOCTL_VIRTGPU_MAP VGP_IOWR(0x01, struct drm_virtgpu_map)
#define DRM_IOCTL_VIRTGPU_EXECBUFFER VGP_IOWR(0x02, struct drm_virtgpu_execbuffer)
#define DRM_IOCTL_VIRTGPU_GETPARAM VGP_IOWR(0x03, struct drm_virtgpu_getparam)
#define DRM_IOCTL_VIRTGPU_WAIT VGP_IOWR(0x08, struct drm_virtgpu_3d_wait)
#define DRM_IOCTL_VIRTGPU_GET_CAPS VGP_IOWR(0x09, struct drm_virtgpu_get_caps)
#define DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB VGP_IOWR(0x0a, struct drm_virtgpu_resource_create_blob)
#define DRM_IOCTL_VIRTGPU_CONTEXT_INIT VGP_IOWR(0x0b, struct drm_virtgpu_context_init)
#define DRM_IOCTL_GEM_CLOSE _IOW('d', 0x09, struct drm_gem_close)
#define DRM_IOCTL_SYNCOBJ_CREATE _IOWR('d', 0xBF, struct drm_syncobj_create)
#define DRM_IOCTL_SYNCOBJ_DESTROY _IOWR('d', 0xC0, struct drm_syncobj_destroy)
#define DRM_IOCTL_SYNCOBJ_WAIT _IOWR('d', 0xC3, struct drm_syncobj_wait)
#define SYNC_IOC_FILE_INFO _IOWR('>', 4, struct sync_file_info)

#define VIRTGPU_EXECBUF_FENCE_FD_OUT 0x02
#define VIRTGPU_EXECBUF_RING_IDX 0x04
#define VIRTGPU_PARAM_3D_FEATURES 1
#define VIRTGPU_PARAM_CAPSET_QUERY_FIX 2
#define VIRTGPU_PARAM_RESOURCE_BLOB 3
#define VIRTGPU_PARAM_HOST_VISIBLE 4
#define VIRTGPU_PARAM_CROSS_DEVICE 5
#define VIRTGPU_PARAM_CONTEXT_INIT 6
#define VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs 7
#define VIRTGPU_BLOB_MEM_HOST3D 0x0002
#define VIRTGPU_BLOB_FLAG_USE_MAPPABLE 0x0001
#define VIRTGPU_BLOB_FLAG_USE_SHAREABLE 0x0002
#define VIRTGPU_CONTEXT_PARAM_CAPSET_ID 0x0001
#define VIRTGPU_CONTEXT_PARAM_NUM_RINGS 0x0002
#define VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK 0x0003
#define DEFAULT_RINGS 4
#define GO_FILE "/tmp/gp.go"

/* ---- result line ---------------------------------------------------------------------------------------------------------------------------------- */

static char jbuf[16384];
static size_t jlen;
static char failed[2048];
static int nfailed;

static void jraw(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void jraw(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(jbuf + jlen, sizeof(jbuf) - jlen, fmt, ap);
    va_end(ap);
    if (n > 0 && (size_t)n < sizeof(jbuf) - jlen)
        jlen += (size_t)n;
}

#define JI(k, v) jraw(",\"%s\":%lld", (k), (long long)(v))
#define JS(k, v) jraw(",\"%s\":\"%s\"", (k), (v))

static void chk(int cond, const char *name)
{
    if (cond)
        return;
    nfailed++;
    snprintf(failed + strlen(failed), sizeof(failed) - strlen(failed), "%s\"%s\"", failed[0] ? "," : "", name);
}

static u64 now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000u + (u64)ts.tv_nsec / 1000000u;
}

static u64 now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

/* ---- the device ----------------------------------------------------------------------------------------------------------------------------------- */

static char node[300];
static int node_known;

static int ioc(int fd, unsigned long req, void *arg)
{
    int r;

    do
        r = ioctl(fd, req, arg);
    while (r < 0 && errno == EINTR);
    return r < 0 ? -errno : 0;
}

/* /dev/dri/renderD* (the controller's init mounts a tmpfs on /dev, so the node may be missing: create it, c 226:128 is the first render node). */
static int find_node(void)
{
    DIR *d;
    struct dirent *e;

    if (node_known)
        return 0;
    d = opendir("/dev/dri");
    while (d != NULL && (e = readdir(d)) != NULL)
        if (!strncmp(e->d_name, "renderD", 7)) {
            snprintf(node, sizeof(node), "/dev/dri/%s", e->d_name);
            node_known = 1;
            break;
        }
    if (d != NULL)
        closedir(d);
    if (node_known)
        return 0;
    mkdir("/dev/dri", 0755);
    if (mknod("/dev/dri/renderD128", S_IFCHR | 0600, makedev(226, 128)) != 0 && errno != EEXIST)
        return -errno;
    snprintf(node, sizeof(node), "/dev/dri/renderD128");
    node_known = 1;
    return 0;
}

static int open_dev(void)
{
    int fd;

    if (find_node() != 0)
        return -ENODEV;
    fd = open(node, O_RDWR | O_CLOEXEC);
    return fd < 0 ? -errno : fd;
}

static int getparam(int fd, u64 param, int *value)
{
    struct drm_virtgpu_getparam gp;
    int v = -1, e;

    memset(&gp, 0, sizeof(gp));
    gp.param = param;
    gp.value = (u64)(uintptr_t)&v;
    e = ioc(fd, DRM_IOCTL_VIRTGPU_GETPARAM, &gp);
    *value = v;
    return e;
}

static int ctx_init(int fd, int rings)
{
    u8 capset[160];                             /* a program that never read this much of it gets no Venus context (virtgpu_gtt.c) */
    struct drm_virtgpu_get_caps gc = { .cap_set_id = GP_CAPSET_ID, .addr = (u64)(uintptr_t)capset, .size = sizeof(capset) };
    struct drm_virtgpu_context_set_param p[3];
    struct drm_virtgpu_context_init ci;
    const int e = ioc(fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &gc);

    if (e)
        return e;
    memset(p, 0, sizeof(p));
    p[0].param = VIRTGPU_CONTEXT_PARAM_CAPSET_ID;
    p[0].value = GP_CAPSET_ID;
    p[1].param = VIRTGPU_CONTEXT_PARAM_NUM_RINGS;
    p[1].value = (u64)rings;
    p[2].param = VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK;
    p[2].value = 0;
    memset(&ci, 0, sizeof(ci));
    ci.num_params = 3;
    ci.ctx_set_params = (u64)(uintptr_t)p;
    return ioc(fd, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &ci);
}

/* open + context init; returns the fd or -errno (the descriptor is closed on failure) */
static int open_ctx(int rings)
{
    int fd = open_dev(), e;

    if (fd < 0)
        return fd;
    e = ctx_init(fd, rings);
    if (e) {
        close(fd);
        return e;
    }
    return fd;
}

struct bo {
    u32 handle, res;
    u64 size, blob_id;
    u8 *map;
};

static int blob_create(int fd, u64 size, u64 blob_id, struct bo *b)
{
    struct drm_virtgpu_resource_create_blob rc;
    int e;

    memset(&rc, 0, sizeof(rc));
    rc.blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
    rc.blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE | VIRTGPU_BLOB_FLAG_USE_SHAREABLE;
    rc.size = size;
    rc.blob_id = blob_id;
    e = ioc(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &rc);
    if (e)
        return e;
    memset(b, 0, sizeof(*b));
    b->handle = rc.bo_handle;
    b->res = rc.res_handle;
    b->size = size;
    b->blob_id = blob_id;
    return 0;
}

/* MAP + mmap(RW, shared) */
static int blob_map(int fd, struct bo *b)
{
    struct drm_virtgpu_map m;
    void *p;
    int e;

    memset(&m, 0, sizeof(m));
    m.handle = b->handle;
    e = ioc(fd, DRM_IOCTL_VIRTGPU_MAP, &m);
    if (e)
        return e;
    p = mmap(NULL, (size_t)((b->size + 4095u) & ~4095ull), PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)m.offset);
    if (p == MAP_FAILED)
        return -errno;
    b->map = p;
    return 0;
}

static void blob_unmap(struct bo *b)
{
    if (b->map != NULL)
        munmap(b->map, (size_t)((b->size + 4095u) & ~4095ull));
    b->map = NULL;
}

static int gem_close(int fd, u32 handle)
{
    struct drm_gem_close c;

    memset(&c, 0, sizeof(c));
    c.handle = handle;
    return ioc(fd, DRM_IOCTL_GEM_CLOSE, &c);
}

/* An EXECBUFFER of `dw` command dwords on `ring`; bo handles optional; *fence_fd gets the out fence (-1: not requested). */
static int execbuf(int fd, const u32 *cmd, u32 dw, u32 ring, const u32 *handles, u32 nh, int want_fence, int *fence_fd)
{
    struct drm_virtgpu_execbuffer x;
    int e;

    memset(&x, 0, sizeof(x));
    x.flags = VIRTGPU_EXECBUF_RING_IDX | (want_fence ? VIRTGPU_EXECBUF_FENCE_FD_OUT : 0);
    x.size = dw * 4u;
    x.command = (u64)(uintptr_t)cmd;
    x.bo_handles = (u64)(uintptr_t)handles;
    x.num_bo_handles = nh;
    x.fence_fd = -1;
    x.ring_idx = ring;
    e = ioc(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &x);
    if (fence_fd != NULL)
        *fence_fd = e ? -1 : x.fence_fd;
    return e;
}

static int script_exec(int fd, u32 ring, u32 op, u64 a, const u32 *handles, u32 nh, int want_fence, int *fence_fd)
{
    u32 cmd[4] = { GP_MAGIC, op, (u32)a, (u32)(a >> 32) };

    return execbuf(fd, cmd, 4, ring, handles, nh, want_fence, fence_fd);
}

/* 1 = signalled, 0 = not within ms, -errno */
static int fence_wait(int fence_fd, int ms)
{
    struct pollfd pf = { fence_fd, POLLIN, 0 };
    int r = poll(&pf, 1, ms);

    return r < 0 ? -errno : (r > 0 ? 1 : 0);
}

static int fence_status(int fence_fd)
{
    struct sync_file_info si;

    memset(&si, 0, sizeof(si));
    if (ioc(fence_fd, SYNC_IOC_FILE_INFO, &si))
        return -1000;
    return si.status;
}

static sigjmp_buf jb;
static volatile sig_atomic_t guarded;
static void on_fault(int s)
{
    (void)s;
    if (guarded)
        siglongjmp(jb, 1);
    _exit(99);
}

static void install_fault(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_fault;
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
}

/* ---- modes ---------------------------------------------------------------------------------------------------------------------------------------- */

static void mode_caps(int argc, char **argv)
{
    static const char *const names[] = { "3d_features", "capset_query_fix", "resource_blob", "host_visible", "cross_device", "context_init", "supported_capset_ids" };
    int fd = open_dev(), i, v;
    u32 len = GP_CAPSET_BUILTIN_LEN;
    static u8 expect[4096], got[4096 + 128];
    int have_expect = 0, a;

    chk(fd >= 0, "open");
    if (fd < 0) {
        JI("errno", -fd);
        return;
    }
    JS("node", node);
    for (a = 0; a < argc; a++) {
        if (!strcmp(argv[a], "--expect-builtin")) {
            for (i = 0; i < (int)len; i++)
                expect[i] = gp_capset_byte((u32)i);
            have_expect = 1;
        } else if (a + 1 < argc && !strcmp(argv[a], "--expect-hex")) {
            const char *h = argv[++a];
            size_t n = strlen(h) / 2, k;

            for (k = 0; k < n && k < sizeof(expect); k++) {
                unsigned v2 = 0;

                sscanf(h + 2 * k, "%2x", &v2);
                expect[k] = (u8)v2;
            }
            chk(n > 0 && n % 4 == 0 && n <= sizeof(expect), "expect-hex");
            len = (u32)n;
            have_expect = n > 0;
        } else if (a + 1 < argc && !strcmp(argv[a], "--expect-file")) {
            FILE *f = fopen(argv[++a], "rb");
            size_t n = f ? fread(expect, 1, sizeof(expect), f) : 0;

            if (f)
                fclose(f);
            chk(n > 0 && n % 4 == 0, "expect-file");
            len = (u32)n;
            have_expect = n > 0;
        }
    }
    for (i = 0; i < 7; i++) {
        int e = getparam(fd, (u64)(i + 1), &v);

        chk(e == 0, names[i]);
        JI(names[i], v);
        if (i == 0)
            chk(v == 1, "3d_features=1");
        if (i == 1)
            chk(v == 1, "capset_query_fix=1");
        if (i == 2)
            chk(v == 1, "resource_blob=1");
        if (i == 3)
            chk(v == 1, "host_visible=1");
        if (i == 5)
            chk(v == 1, "context_init=1");
        if (i == 6)
            chk(v >= 0 && ((v >> GP_CAPSET_ID) & 1) == 1, "capset4_supported");
    }
    {
        struct drm_virtgpu_get_caps gc;
        int e;
        u32 k, extra_untouched = 0;

        memset(got, 0xee, sizeof(got));
        memset(&gc, 0, sizeof(gc));
        gc.cap_set_id = GP_CAPSET_ID;
        gc.cap_set_ver = 0;
        gc.addr = (u64)(uintptr_t)got;
        gc.size = len + 64;               /* more than the capset: the driver copies min(size, capset size), so the tail stays untouched */
        e = ioc(fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &gc);
        chk(e == 0, "get_caps");
        JI("get_caps_errno", -e);
        for (k = len; k < len + 64; k++)
            extra_untouched += got[k] == 0xee;
        chk(extra_untouched == 64, "capset-length");
        if (have_expect)
            chk(memcmp(got, expect, len) == 0, "capset-equal");
        JI("capset_bytes", len);
        jraw(",\"capset_fnv\":\"%016llx\"", (unsigned long long)gp_fnv(got, len));
        {
            struct drm_virtgpu_get_caps bad;

            memset(&bad, 0, sizeof(bad));
            bad.cap_set_id = 5;                      /* a capset the device does not have */
            bad.addr = (u64)(uintptr_t)got;
            bad.size = 16;
            e = ioc(fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &bad);
            chk(e == -EINVAL, "capset-5-rejected");
        }
    }
    close(fd);
}

static void mode_ctx(int argc, char **argv)
{
    int n = argc > 0 ? atoi(argv[0]) : 50, i, bad = 0, first = 0;
    u64 t0 = now_ms(), worst = 0;

    for (i = 0; i < n; i++) {
        u64 t1 = now_ms();
        int fd = open_ctx(DEFAULT_RINGS);

        if (fd < 0) {
            bad++;
            if (!first)
                first = -fd;
        } else {
            close(fd);
        }
        if (now_ms() - t1 > worst)
            worst = now_ms() - t1;
    }
    JI("contexts", n);
    JI("failed_contexts", bad);
    JI("first_errno", first);
    JI("worst_ms", worst);
    JI("elapsed_ms", now_ms() - t0);
    chk(bad == 0, "contexts");
}

static int errno_by_name(const char *s)
{
    if (!strcmp(s, "ENODEV"))
        return ENODEV;
    if (!strcmp(s, "ENOSPC"))
        return ENOSPC;
    if (!strcmp(s, "ETIMEDOUT"))
        return ETIMEDOUT;
    if (!strcmp(s, "EINVAL"))
        return EINVAL;
    return atoi(s);
}

static void mode_ctxfail(int argc, char **argv)
{
    u64 bound = argc > 0 ? strtoull(argv[0], NULL, 0) : 1000, t0 = now_ms(), dt;
    int want[4], nwant = 0, a, fd, ok_errno = 0;

    for (a = 1; a < argc && nwant < 4; a++)
        want[nwant++] = errno_by_name(argv[a]);
    if (nwant == 0)
        want[nwant++] = ENODEV;
    fd = open_ctx(DEFAULT_RINGS);
    dt = now_ms() - t0;
    JI("errno", fd < 0 ? -fd : 0);
    JI("elapsed_ms", dt);
    JI("bound_ms", bound);
    for (a = 0; a < nwant; a++)
        ok_errno |= fd == -want[a];
    chk(fd < 0, "context-init-failed");
    chk(ok_errno, "errno-expected");
    chk(dt <= bound, "bounded");
    if (fd >= 0)
        close(fd);
}

/* One CONTEXT_INIT whose outcome is recorded; ok iff it finished (either way) within BOUND_MS. */
static void mode_ctxtry(int argc, char **argv)
{
    u64 bound = argc > 0 ? strtoull(argv[0], NULL, 0) : 12000, t0 = now_ms(), dt;
    int fd = open_ctx(DEFAULT_RINGS);

    dt = now_ms() - t0;
    JI("errno", fd < 0 ? -fd : 0);
    JI("elapsed_ms", dt);
    JI("bound_ms", bound);
    chk(dt <= bound, "bounded");
    if (fd >= 0)
        close(fd);
}

static void mode_quota(int argc, char **argv)
{
    int max = argc > 0 ? atoi(argv[0]) : 8, i, opened = 0, first = 0, again;
    int *fds = calloc((size_t)max + 8u, sizeof(*fds));
    u64 t0 = now_ms();

    for (i = 0; i < max + 4; i++) {
        int fd = open_ctx(DEFAULT_RINGS);

        if (fd < 0) {
            first = -fd;
            break;
        }
        fds[opened++] = fd;
    }
    JI("opened", opened);
    JI("first_errno", first);
    JI("elapsed_ms", now_ms() - t0);
    chk(opened == max, "contexts-up-to-limit");
    chk(first == ENOSPC, "next-is-ENOSPC");
    for (i = 0; i < opened; i++)
        close(fds[i]);
    usleep(300000);
    again = open_ctx(DEFAULT_RINGS);
    JI("reopen_errno", again < 0 ? -again : 0);
    chk(again >= 0, "slots-freed");
    if (again >= 0)
        close(again);
    free(fds);
}

static void mode_blob(int argc, char **argv)
{
    u64 size = argc > 0 ? strtoull(argv[0], NULL, 0) : 4096;
    int count = argc > 1 ? atoi(argv[1]) : 1, i, a_ok = 0, c_ok = 0, made = 0;
    int fd = open_ctx(DEFAULT_RINGS);
    u64 t0 = now_ms(), worst_fence = 0;

    chk(fd >= 0, "context");
    JI("context_errno", fd < 0 ? -fd : 0);
    if (fd < 0)
        return;
    for (i = 0; i < count; i++) {
        struct bo b;
        int e = blob_create(fd, size, 5000u + (u64)i, &b), ffd = -1;
        u64 first = 0, t1;
        struct drm_virtgpu_3d_wait w;

        if (e) {
            JI("blob_errno", -e);
            chk(0, "blob-create");
            break;
        }
        made++;
        e = blob_map(fd, &b);
        if (e) {
            JI("map_errno", -e);
            chk(0, "blob-map");
            gem_close(fd, b.handle);
            break;
        }
        if (gp_verify(b.map, size, GP_PAT_A, b.blob_id, &first) == 0)
            a_ok++;
        else
            chk(0, "pattern-A-from-peer");
        gp_fill(b.map, size, GP_PAT_B, b.blob_id);
        t1 = now_ms();
        e = script_exec(fd, (u32)(i % DEFAULT_RINGS), GP_OP_BLOBCHECK, b.blob_id, &b.handle, 1, 1, &ffd);
        if (e) {
            JI("execbuf_errno", -e);
            chk(0, "execbuf");
        } else {
            int st = fence_wait(ffd, 10000);

            chk(st == 1, "fence-signalled");
            if (now_ms() - t1 > worst_fence)
                worst_fence = now_ms() - t1;
            if (st == 1) {
                chk(fence_status(ffd) == 1, "fence-status-ok");
                if (gp_verify(b.map, size, GP_PAT_C, b.blob_id, &first) == 0)
                    c_ok++;
                else
                    chk(0, "pattern-C-from-peer");
            }
            close(ffd);
        }
        memset(&w, 0, sizeof(w));
        w.handle = b.handle;
        chk(ioc(fd, DRM_IOCTL_VIRTGPU_WAIT, &w) == 0, "virtgpu-wait");
        blob_unmap(&b);
        chk(gem_close(fd, b.handle) == 0, "gem-close");
    }
    JI("size", size);
    JI("blobs", made);
    JI("pattern_a_ok", a_ok);
    JI("pattern_c_ok", c_ok);
    JI("worst_fence_ms", worst_fence);
    JI("elapsed_ms", now_ms() - t0);
    chk(made == count && a_ok == count && c_ok == count, "blobs");
    close(fd);
}

static void mode_many(int argc, char **argv)
{
    int n = argc > 0 ? atoi(argv[0]) : 256, i, made = 0, mapped = 0, a_ok = 0, c_ok = 0;
    int fd = open_ctx(DEFAULT_RINGS);
    struct bo *bs = calloc((size_t)n, sizeof(*bs));
    u64 t0 = now_ms();

    chk(fd >= 0, "context");
    JI("context_errno", fd < 0 ? -fd : 0);
    if (fd < 0)
        return;
    for (i = 0; i < n; i++) {
        if (blob_create(fd, 4096, 9000u + (u64)i, &bs[i]) != 0) {
            JI("create_failed_at", i);
            break;
        }
        made++;
        if (blob_map(fd, &bs[i]) != 0) {
            JI("map_failed_at", i);
            break;
        }
        mapped++;
        if (gp_verify(bs[i].map, 4096, GP_PAT_A, bs[i].blob_id, NULL) == 0)
            a_ok++;
        gp_fill(bs[i].map, 4096, GP_PAT_B, bs[i].blob_id);
    }
    for (i = 0; i < mapped; i += 16) {               /* a sample of them proves the peer sees B and the guest sees C */
        int ffd = -1;

        if (script_exec(fd, (u32)(i % DEFAULT_RINGS), GP_OP_BLOBCHECK, bs[i].blob_id, &bs[i].handle, 1, 1, &ffd) == 0) {
            if (fence_wait(ffd, 10000) == 1 && gp_verify(bs[i].map, 4096, GP_PAT_C, bs[i].blob_id, NULL) == 0)
                c_ok++;
            close(ffd);
        }
    }
    for (i = 0; i < mapped; i++)
        blob_unmap(&bs[i]);
    for (i = 0; i < made; i++)
        gem_close(fd, bs[i].handle);
    JI("requested", n);
    JI("created", made);
    JI("mapped", mapped);
    JI("pattern_a_ok", a_ok);
    JI("sample_c_ok", c_ok);
    JI("elapsed_ms", now_ms() - t0);
    chk(made == n && mapped == n && a_ok == n && c_ok == (n + 15) / 16, "many-blobs");
    free(bs);
    close(fd);
}

static void mode_fence(int argc, char **argv)
{
    int rings = argc > 0 ? atoi(argv[0]) : 2, n = argc > 1 ? atoi(argv[1]) : 6, r, k, total = rings * n, done = 0, viol = 0, fail_exec = 0;
    int fd = open_ctx(rings);
    int *ff = calloc((size_t)total, sizeof(*ff));
    char *sig = calloc((size_t)total, 1);
    u64 t0 = now_ms(), dl;

    chk(fd >= 0, "context");
    JI("context_errno", fd < 0 ? -fd : 0);
    if (fd < 0)
        return;
    for (k = 0; k < n; k++)
        for (r = 0; r < rings; r++) {
            u64 ms = (k % 3 == 0) ? 40 : 3;             /* an early submit is slow, later ones are quick: they must still complete after it, per ring */
            int e = script_exec(fd, (u32)r, GP_OP_DELAY, ms, NULL, 0, 1, &ff[r * n + k]);

            if (e) {
                fail_exec++;
                ff[r * n + k] = -1;
            }
        }
    chk(fail_exec == 0, "execbuf");
    dl = now_ms() + 20000;
    while (done + fail_exec < total && now_ms() < dl) {
        int i;

        for (i = total - 1; i >= 0; i--)                       /* newest first: a later fence seen signalled must find every earlier one of its ring signalled */
            if (!sig[i] && ff[i] >= 0 && fence_wait(ff[i], 0) == 1) {
                sig[i] = 1;
                done++;
            }
        for (r = 0; r < rings; r++)
            for (k = 1; k < n; k++)
                if (sig[r * n + k] && !sig[r * n + k - 1] && ff[r * n + k - 1] >= 0 && fence_wait(ff[r * n + k - 1], 0) != 1)
                    viol++;
        usleep(1000);
    }
    for (k = 0; k < total; k++)
        if (ff[k] >= 0)
            close(ff[k]);
    JI("rings", rings);
    JI("per_ring", n);
    JI("completed", done);
    JI("order_violations", viol);
    JI("elapsed_ms", now_ms() - t0);
    chk(done == total - fail_exec && viol == 0, "fences-in-order");
    free(ff);
    free(sig);
    close(fd);
}

static void mode_syncobj(void)
{
    int fd = open_ctx(DEFAULT_RINGS), e;
    struct drm_syncobj_create sc;
    struct drm_virtgpu_execbuffer x;
    struct drm_virtgpu_execbuffer_syncobj out;
    struct drm_syncobj_wait sw;
    struct drm_syncobj_destroy sd;
    u32 cmd[4] = { GP_MAGIC, GP_OP_DELAY, 30, 0 }, handle;

    chk(fd >= 0, "context");
    if (fd < 0)
        return;
    memset(&sc, 0, sizeof(sc));
    e = ioc(fd, DRM_IOCTL_SYNCOBJ_CREATE, &sc);
    JI("syncobj_create_errno", -e);
    chk(e == 0, "syncobj-create");
    if (e) {
        close(fd);
        return;
    }
    handle = sc.handle;
    memset(&out, 0, sizeof(out));
    out.handle = handle;
    memset(&x, 0, sizeof(x));
    x.flags = VIRTGPU_EXECBUF_RING_IDX;
    x.size = sizeof(cmd);
    x.command = (u64)(uintptr_t)cmd;
    x.ring_idx = 1;
    x.fence_fd = -1;
    x.syncobj_stride = sizeof(out);
    x.num_out_syncobjs = 1;
    x.out_syncobjs = (u64)(uintptr_t)&out;
    e = ioc(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &x);
    JI("execbuf_errno", -e);
    chk(e == 0, "execbuf-out-syncobj");
    if (e == 0) {
        memset(&sw, 0, sizeof(sw));
        sw.handles = (u64)(uintptr_t)&handle;
        sw.count_handles = 1;
        sw.flags = 1;                                  /* WAIT_ALL */
        sw.timeout_nsec = (int64_t)(now_ns() + 8000000000ull);
        e = ioc(fd, DRM_IOCTL_SYNCOBJ_WAIT, &sw);
        JI("syncobj_wait_errno", -e);
        chk(e == 0, "syncobj-wait");
    }
    memset(&sd, 0, sizeof(sd));
    sd.handle = handle;
    chk(ioc(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &sd) == 0, "syncobj-destroy");
    close(fd);
}

static void mode_exec(void)
{
    int fd = open_ctx(DEFAULT_RINGS);
    struct bo b;
    struct drm_virtgpu_map m;
    void *p;
    size_t len = 4096;

    chk(fd >= 0, "context");
    if (fd < 0)
        return;
    chk(blob_create(fd, len, 31337, &b) == 0, "blob-create");
    memset(&m, 0, sizeof(m));
    m.handle = b.handle;
    chk(ioc(fd, DRM_IOCTL_VIRTGPU_MAP, &m) == 0, "map");
    p = mmap(NULL, len, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED, fd, (off_t)m.offset);
    JI("mmap_rwx_errno", p == MAP_FAILED ? errno : 0);
    chk(p == MAP_FAILED && errno == EPERM, "mmap-exec-EPERM");
    if (p != MAP_FAILED)
        munmap(p, len);
    p = mmap(NULL, len, PROT_READ | PROT_EXEC, MAP_SHARED, fd, (off_t)m.offset);
    JI("mmap_rx_errno", p == MAP_FAILED ? errno : 0);
    chk(p == MAP_FAILED && errno == EPERM, "mmap-rx-EPERM");
    if (p != MAP_FAILED)
        munmap(p, len);
    p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)m.offset);
    chk(p != MAP_FAILED, "mmap-rw");
    if (p != MAP_FAILED) {
        int r = mprotect(p, len, PROT_READ | PROT_EXEC);

        JI("mprotect_x_errno", r ? errno : 0);
        chk(r != 0 && errno == EACCES, "mprotect-exec-EACCES");
        chk(mprotect(p, len, PROT_READ) == 0, "mprotect-ro-ok");
        chk(gp_verify(p, len, GP_PAT_A, 31337, NULL) == 0, "still-readable");
        munmap(p, len);
    }
    gem_close(fd, b.handle);
    close(fd);
}

static int go_present(void)
{
    struct stat st;

    return stat(GO_FILE, &st) == 0;
}

static void mode_hot(int argc, char **argv)
{
    const char *kind = argc > 0 ? argv[0] : "idle";
    int inflight = !strcmp(kind, "inflight"), is_fence = !strcmp(kind, "fence") || inflight, is_blob = !strcmp(kind, "blob");
    int fd = open_ctx(2), ffd = -1, e;
    struct bo b;
    u64 t0, dl;
    int fence_state = -9, fence_stat = -9;

    memset(&b, 0, sizeof(b));
    chk(fd >= 0, "context");
    JI("context_errno", fd < 0 ? -fd : 0);
    if (fd < 0)
        return;
    install_fault();
    if (is_fence) {
        e = script_exec(fd, 0, inflight ? GP_OP_DIE_RECV : GP_OP_HOLD, 0, NULL, 0, 1, &ffd);
        JI("setup_exec_errno", -e);
        chk(e == 0, "setup-execbuf");
        if (!inflight)
            chk(fence_wait(ffd, 100) == 0, "fence-outstanding");
    } else if (is_blob) {
        chk(blob_create(fd, 65536, 424242, &b) == 0, "blob-create");
        chk(blob_map(fd, &b) == 0, "blob-map");
        chk(b.map != NULL && gp_verify(b.map, 65536, GP_PAT_A, 424242, NULL) == 0, "pattern-A");
    }
    printf("{\"fixture\":\"gpu_probe\",\"event\":\"ready\",\"mode\":\"hot\",\"kind\":\"%s\"}\n", kind);
    fflush(stdout);
    t0 = now_ms();
    dl = t0 + 60000;
    while (now_ms() < dl) {
        if (go_present())
            break;
        if (ffd >= 0 && fence_wait(ffd, 0) == 1)
            break;
        usleep(10000);
    }
    JI("wait_ms", now_ms() - t0);
    chk(now_ms() < dl, "go-or-fence-arrived");
    if (ffd >= 0) {
        u64 t1 = now_ms();

        fence_state = fence_wait(ffd, 15000);
        JI("fence_signal_ms", now_ms() - t1);
        fence_stat = fence_state == 1 ? fence_status(ffd) : -9;
        JI("fence_signalled", fence_state);
        JI("fence_status", fence_stat);
        chk(fence_state == 1, "fence-completed-after-loss");
        close(ffd);
    }
    if (is_blob && b.map != NULL) {
        volatile u64 bad = ~0ull;

        guarded = 1;
        if (sigsetjmp(jb, 1) == 0)
            bad = gp_verify(b.map, 65536, GP_PAT_A, 424242, NULL);
        guarded = 0;
        JI("stale_mismatch", (long long)bad);
        chk(bad == 0, "mapping-stale-but-readable");
        blob_unmap(&b);
        e = gem_close(fd, b.handle);
        JI("gem_close_errno", -e);
        chk(e == 0, "blob-released");
    }
    {
        u64 t1 = now_ms();
        int fence2 = -1;

        e = script_exec(fd, 1, GP_OP_MARK, 1, NULL, 0, 1, &fence2);
        JI("old_ctx_exec_errno", -e);
        JI("old_ctx_exec_ms", now_ms() - t1);
        chk(now_ms() - t1 < 15000, "old-ctx-exec-bounded");
        if (e == 0 && fence2 >= 0) {
            int st = fence_wait(fence2, 15000);

            JI("old_ctx_fence_signalled", st);
            chk(st == 1, "old-ctx-fence-completes");
            close(fence2);
        }
    }
    {
        u64 t1 = now_ms();
        struct bo nb;

        e = blob_create(fd, 4096, 7, &nb);
        JI("old_ctx_blob_errno", -e);
        JI("old_ctx_blob_ms", now_ms() - t1);
        chk(now_ms() - t1 < 15000, "old-ctx-blob-bounded");
        if (e == 0)
            gem_close(fd, nb.handle);
    }
    {
        u64 t1 = now_ms();

        close(fd);
        JI("close_ms", now_ms() - t1);
        chk(now_ms() - t1 < 15000, "close-bounded");
    }
    {
        u64 t1 = now_ms();
        int nfd = open_ctx(2);

        JI("new_ctx_errno", nfd < 0 ? -nfd : 0);
        JI("new_ctx_ms", now_ms() - t1);
        chk(now_ms() - t1 < 15000, "new-ctx-bounded");
        if (nfd >= 0)
            close(nfd);
    }
}

int main(int argc, char **argv)
{
    const char *mode;
    int ok;

    if (argc < 2) {
        fprintf(stderr, "usage: gpu_probe {caps|ctx|ctxfail|ctxtry|quota|blob|many|fence|syncobj|exec|hot|go} [args]\n");
        return 2;
    }
    mode = argv[1];
    if (!strcmp(mode, "go")) {
        int fd = open(GO_FILE, O_WRONLY | O_CREAT, 0644);

        if (fd >= 0)
            close(fd);
        printf("{\"fixture\":\"gpu_probe\",\"mode\":\"go\",\"ok\":%s,\"failed\":[]}\n", fd >= 0 ? "true" : "false");
        return fd >= 0 ? 0 : 1;
    }
    if (!strcmp(mode, "hot"))
        unlink(GO_FILE);
    setvbuf(stdout, NULL, _IOLBF, 0);
    jraw("{\"fixture\":\"gpu_probe\",\"mode\":\"%s\"", mode);
    if (!strcmp(mode, "caps"))
        mode_caps(argc - 2, argv + 2);
    else if (!strcmp(mode, "ctx"))
        mode_ctx(argc - 2, argv + 2);
    else if (!strcmp(mode, "ctxfail"))
        mode_ctxfail(argc - 2, argv + 2);
    else if (!strcmp(mode, "ctxtry"))
        mode_ctxtry(argc - 2, argv + 2);
    else if (!strcmp(mode, "quota"))
        mode_quota(argc - 2, argv + 2);
    else if (!strcmp(mode, "blob"))
        mode_blob(argc - 2, argv + 2);
    else if (!strcmp(mode, "many"))
        mode_many(argc - 2, argv + 2);
    else if (!strcmp(mode, "fence"))
        mode_fence(argc - 2, argv + 2);
    else if (!strcmp(mode, "syncobj"))
        mode_syncobj();
    else if (!strcmp(mode, "exec"))
        mode_exec();
    else if (!strcmp(mode, "hot"))
        mode_hot(argc - 2, argv + 2);
    else {
        fprintf(stderr, "unknown mode %s\n", mode);
        return 2;
    }
    ok = nfailed == 0;
    jraw(",\"ok\":%s,\"failed\":[%s]}", ok ? "true" : "false", failed);
    puts(jbuf);
    return ok ? 0 : 1;
}
