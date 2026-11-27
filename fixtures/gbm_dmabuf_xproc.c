/* B17 (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.11 S1): GBM + EGL/GLES (zink on Venus) dma-buf export and import across TWO Linux processes, on the LKL guest's virtio-gpu.
 *
 *   gbm_dmabuf_xproc                      exporter
 *   gbm_dmabuf_xproc --import FD0 FD1 W H STRIDE_SRC STRIDE_DST MOD_HI MOD_LO   importer (exec'd by the exporter, descriptors inherited)
 *
 * The exporter makes two LINEAR GBM buffers (source and destination), fills the source through the exported descriptor, then runs the importer in a second process, which
 * imports both through gbm_bo_import + EGLImage, draws a texture of the source into the destination (colors inverted) on the GPU and reads the result back. The exporter then
 * reads the destination through ITS mapping: the GPU's writes must be visible there. Every check is one JSON line; the exit status is 0 only if all of them hold.
 * Env GBM_XPROC_NODE selects the render node (default /dev/dri/renderD128). */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR 0ull
#endif

static int failures;
static void check(const char *name, bool ok, const char *detail)
{
    printf("{\"check\":\"%s\",\"ok\":%s%s%s%s}\n", name, ok ? "true" : "false", detail ? ",\"detail\":\"" : "", detail ? detail : "", detail ? "\"" : "");
    fflush(stdout);
    if (!ok)
        failures++;
}
#define CHECKF(name, ok, ...) do { char _d[256]; snprintf(_d, sizeof(_d), __VA_ARGS__); check(name, ok, _d); } while (0)

static uint32_t pattern(unsigned x, unsigned y) { return 0xff000000u | ((x * 2 & 0xff) << 16) | ((y * 3 & 0xff) << 8) | ((x ^ y) & 0xff); }
static uint32_t inverted(uint32_t p) { return 0xff000000u | (~p & 0x00ffffffu); }

static struct gbm_device *open_gbm(int *fd_out)
{
    const char *node = getenv("GBM_XPROC_NODE") ? getenv("GBM_XPROC_NODE") : "/dev/dri/renderD128";
    int fd = open(node, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        CHECKF("open_node", false, "%s: %s", node, strerror(errno));
        return NULL;
    }
    struct gbm_device *dev = gbm_create_device(fd);
    CHECKF("gbm_device", dev != NULL, "%s backend=%s", node, dev ? gbm_device_get_backend_name(dev) : "none");
    *fd_out = fd;
    return dev;
}

static struct gbm_bo *make_bo(struct gbm_device *dev, unsigned w, unsigned h)
{
    uint64_t mod = DRM_FORMAT_MOD_LINEAR;
    return gbm_bo_create_with_modifiers(dev, w, h, GBM_FORMAT_ARGB8888, &mod, 1);
}

/* CPU access through the dma-buf itself: the descriptor of a virtio-gpu host blob mmaps */
static uint32_t *map_fd(int fd, size_t length)
{
    void *p = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    return p == MAP_FAILED ? NULL : p;
}

static PFNEGLCREATEIMAGEKHRPROC p_create_image;
static PFNEGLDESTROYIMAGEKHRPROC p_destroy_image;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC p_image_target_texture;
static PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC p_image_target_renderbuffer;

static GLuint compile(GLenum type, const char *source)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        fprintf(stderr, "shader: %s\n", log);
        return 0;
    }
    return shader;
}

static int importer(int argc, char **argv)
{
    if (argc != 10)
        return 2;
    int fd[2] = { atoi(argv[2]), atoi(argv[3]) };
    unsigned w = atoi(argv[4]), h = atoi(argv[5]);
    unsigned stride[2] = { atoi(argv[6]), atoi(argv[7]) };
    uint64_t mod = ((uint64_t)strtoul(argv[8], NULL, 0) << 32) | strtoul(argv[9], NULL, 0);
    int node_fd;
    struct gbm_device *dev = open_gbm(&node_fd);
    if (!dev)
        return 1;
    struct gbm_bo *bo[2];
    for (int i = 0; i < 2; i++) {
        struct gbm_import_fd_modifier_data data = {
            .width = w, .height = h, .format = GBM_FORMAT_ARGB8888, .num_fds = 1, .fds = { fd[i] }, .strides = { (int)stride[i] }, .offsets = { 0 }, .modifier = mod,
        };
        bo[i] = gbm_bo_import(dev, GBM_BO_IMPORT_FD_MODIFIER, &data, GBM_BO_USE_RENDERING);
        CHECKF(i ? "importer_import_dst" : "importer_import_src", bo[i] != NULL, "%s", bo[i] ? "ok" : strerror(errno));
    }
    if (!bo[0] || !bo[1])
        return 1;

    EGLDisplay dpy = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, dev, NULL);
    EGLint major, minor;
    CHECKF("importer_egl_init", dpy != EGL_NO_DISPLAY && eglInitialize(dpy, &major, &minor), "egl %d.%d", major, minor);
    const char *exts = eglQueryString(dpy, EGL_EXTENSIONS);
    CHECKF("importer_egl_extensions", exts && strstr(exts, "EGL_EXT_image_dma_buf_import") != NULL, "%s", exts ? exts : "none");
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint config_attr[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE };
    EGLConfig config;
    EGLint n = 0;
    eglChooseConfig(dpy, config_attr, &config, 1, &n);
    const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, n ? config : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attr);
    bool current = ctx != EGL_NO_CONTEXT && eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
    const char *renderer = current ? (const char *)glGetString(GL_RENDERER) : NULL;
    CHECKF("importer_egl_context", current && renderer != NULL, "%s", renderer ? renderer : "no current context");
    CHECKF("importer_renderer_is_zink", renderer != NULL && strstr(renderer, "zink") != NULL, "%s", renderer ? renderer : "none");
    p_create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    p_destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    p_image_target_texture = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    p_image_target_renderbuffer = (PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC)eglGetProcAddress("glEGLImageTargetRenderbufferStorageOES");
    if (!p_create_image || !p_image_target_texture || !p_image_target_renderbuffer)
        return 1;

    EGLImageKHR image[2];
    for (int i = 0; i < 2; i++) {
        image[i] = p_create_image(dpy, EGL_NO_CONTEXT, EGL_NATIVE_PIXMAP_KHR, bo[i], NULL);
        CHECKF(i ? "importer_egl_image_dst" : "importer_egl_image_src", image[i] != EGL_NO_IMAGE_KHR, "egl error 0x%x", eglGetError());
    }
    if (image[0] == EGL_NO_IMAGE_KHR || image[1] == EGL_NO_IMAGE_KHR)
        return 1;

    GLuint texture, rb, fbo;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    p_image_target_texture(GL_TEXTURE_2D, image[0]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    p_image_target_renderbuffer(GL_RENDERBUFFER, image[1]);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    CHECKF("importer_framebuffer_complete", glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "gl error 0x%x", glGetError());

    GLuint vs = compile(GL_VERTEX_SHADER, "attribute vec2 p; varying vec2 uv; void main(){ uv = p * 0.5 + 0.5; gl_Position = vec4(p, 0.0, 1.0); }");
    GLuint fs = compile(GL_FRAGMENT_SHADER, "precision mediump float; varying vec2 uv; uniform sampler2D t; void main(){ vec4 c = texture2D(t, uv); gl_FragColor = vec4(1.0 - c.rgb, 1.0); }");
    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glBindAttribLocation(program, 0, "p");
    glLinkProgram(program);
    glUseProgram(program);
    static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
    glViewport(0, 0, w, h);
    glDisable(GL_BLEND);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glFinish();
    CHECKF("importer_draw", glGetError() == GL_NO_ERROR, "gl error 0x%x", glGetError());

    uint32_t *read = malloc((size_t)w * h * 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, read);
    /* the GL framebuffer is bottom-up and RGBA: compare the center texel's color channels with the inverted source (the source is a gradient: allow the sampling to be exact for NEAREST) */
    unsigned x = w / 2, y = h / 2;
    uint32_t expect = inverted(pattern(x, h - 1 - y)) ;
    uint32_t got = read[(size_t)(h - 1 - y) * w + x];
    uint32_t got_argb = (got & 0xff00ff00u) | ((got & 0xff) << 16) | ((got >> 16) & 0xff);
    CHECKF("importer_readback_inverted_source", ((got_argb ^ expect) & 0x00ffffffu) == 0, "got %08x expect %08x", got_argb, expect);
    free(read);
    p_destroy_image(dpy, image[0]);
    p_destroy_image(dpy, image[1]);
    return failures ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--import"))
        return importer(argc, argv);

    const unsigned w = 128, h = 96;
    int node_fd;
    struct gbm_device *dev = open_gbm(&node_fd);
    if (!dev)
        return 1;
    struct gbm_bo *bo[2] = { make_bo(dev, w, h), make_bo(dev, w, h) };
    CHECKF("exporter_bo_create", bo[0] && bo[1], "%s", bo[0] && bo[1] ? "two linear ARGB8888 bos" : strerror(errno));
    if (!bo[0] || !bo[1])
        return 1;
    int fd[2];
    unsigned stride[2];
    uint32_t *map[2];
    uint64_t mod = gbm_bo_get_modifier(bo[0]);
    for (int i = 0; i < 2; i++) {
        fd[i] = gbm_bo_get_fd(bo[i]);
        stride[i] = gbm_bo_get_stride(bo[i]);
        map[i] = fd[i] >= 0 ? map_fd(fd[i], (size_t)stride[i] * h) : NULL;
        CHECKF(i ? "exporter_export_dst" : "exporter_export_src", fd[i] >= 0 && map[i] != NULL, "fd %d stride %u modifier %#" PRIx64, fd[i], stride[i], gbm_bo_get_modifier(bo[i]));
        if (fd[i] < 0 || !map[i])
            return 1;
    }
    CHECKF("exporter_linear_modifier", mod == DRM_FORMAT_MOD_LINEAR, "modifier %#" PRIx64, mod);
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++) {
            map[0][(size_t)y * stride[0] / 4 + x] = pattern(x, y);
            map[1][(size_t)y * stride[1] / 4 + x] = 0xff000000u;
        }
    /* the importer gets plain inherited descriptors (no CLOEXEC) */
    int keep[2] = { dup(fd[0]), dup(fd[1]) };
    pid_t child = fork();
    if (child == 0) {
        char a[16][32];
        snprintf(a[0], 32, "%d", keep[0]); snprintf(a[1], 32, "%d", keep[1]); snprintf(a[2], 32, "%u", w); snprintf(a[3], 32, "%u", h);
        snprintf(a[4], 32, "%u", stride[0]); snprintf(a[5], 32, "%u", stride[1]); snprintf(a[6], 32, "%u", (unsigned)(mod >> 32)); snprintf(a[7], 32, "%u", (unsigned)(mod & 0xffffffffu));
        execl("/proc/self/exe", "gbm_dmabuf_xproc", "--import", a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], (char *)NULL);
        _exit(127);
    }
    int status = 0;
    waitpid(child, &status, 0);
    CHECKF("importer_exit", WIFEXITED(status) && WEXITSTATUS(status) == 0, "status %d", status);
    unsigned bad = 0;
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++)
            if (((map[1][(size_t)y * stride[1] / 4 + x] ^ inverted(pattern(x, y))) & 0x00ffffffu) != 0)
                bad++;
    CHECKF("exporter_sees_gpu_writes_of_importer", bad == 0, "%u of %u pixels differ", bad, w * h);
    printf("{\"ok\":%s}\n", failures ? "false" : "true");
    return failures ? 1 : 0;
}
