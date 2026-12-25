/* Guest desktop at a mode change (virtio-gpu KMS, OpenGL ES over virgl -> gpud -> Zink), without a desktop install.
 *
 *   tb-modeswitch [--switches N] [--frames F] [--clients C]
 *
 * The compositor does what KWin 6.8 does with its zoom effect on:
 *   - three scanout buffers per mode, replaced at every change;
 *   - the whole screen is drawn into one offscreen texture of the screen's size, which is then drawn scaled onto the scanout buffer;
 *   - that texture and its framebuffer are made when the size changes and never again: KWin does not look whether the framebuffer is
 *     complete (zoom.cpp, ensureOffscreenData), so one that fails leaves the screen black for as long as the mode lasts;
 *   - a chain of halved blur textures behind the panel, retried at the next frame when it fails (blur.cpp).
 * Every client is a program like Steam's web helper: each round it makes buffers shared with the compositor (dma-buf), textures and
 * framebuffers of its own, draws, hands a buffer over and frees the old ones; it stops at its first failure, as Chromium's GPU process does.
 * Effects: every few frames the compositor makes a burst of textures, a full-screen one among them, uploads into them, samples each on a
 * second texture unit and frees it at once (KWin's window switcher and zoom-out, pf296).  Nothing else uses that unit.
 * The compositor never goes idle, and has more contexts than the one it paints with, as KWin does (its Qt Quick scenes): a mode's burst of
 * effect textures is also made in one of QUICK_CONTEXTS, which is then left alone until its turn comes again, several modes later.
 * Idle contexts: over its first rounds each client makes IDLE_CONTEXTS more OpenGL contexts on the same connection (as Chromium's and Qt's
 * threads have).  Each samples a texture on the second unit, frees it, draws once more without it and is not used again until the end:
 * the texture's memory must come back although only the client's first context goes on.  At the end each must still draw what it had bound.
 * One more program keeps the GPU busy for the whole run, and one texture of HELD_W x HELD_H is freed at the start: the test bed's Vulkan
 * layer never lets go of it (TB_HOLD_BYTES), and nothing else may notice.
 * The screen switches N times between the display's size and 1920x1080; F frames each. One JSON line per mode with what the scanout buffer
 * holds at its end; exit status 0 only when no mode ended black and no buffer, texture or framebuffer failed anywhere. */
#define _GNU_SOURCE
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define SWAPCHAIN 3
#define BLUR_LEVELS 5
#define MAX_CLIENTS 8
#define PANEL_HEIGHT 62
#define EFFECT_EVERY 5
#define QUICK_CONTEXTS 3
#define IDLE_CONTEXTS 8
#define IDLE_EVERY 5
#define IDLE_SIZE 1536
#define HELD_W 1024
#define HELD_H 704

static const char *who = "compositor";
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_texture;
static PFNEGLCREATEIMAGEKHRPROC create_image;
static PFNEGLDESTROYIMAGEKHRPROC destroy_image;
static EGLDisplay display;
static EGLConfig egl_config;
static EGLContext egl_context;
static struct gbm_device *gbm;
static unsigned failures;

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void fail(const char *what, unsigned detail)
{
    failures++;
    printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"failure\",\"what\":\"%s\",\"detail\":\"%#x\"}\n", now_s(), who, what, detail);
    fflush(stdout);
}

static void die(const char *what)
{
    printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"fatal\",\"what\":\"%s\",\"errno\":%d,\"egl\":\"%#x\"}\n", now_s(), who, what, errno, eglGetError());
    fflush(stdout);
    exit(3);
}

/* ---- textures and drawing ---- */
struct target { GLuint texture, fbo; int w, h; bool valid; };
struct buffer { struct gbm_bo *bo; EGLImageKHR image; struct target t; uint32_t fb; };

static bool attach(struct target *t, const char *what)
{
    glGenFramebuffers(1, &t->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->texture, 0);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    t->valid = status == GL_FRAMEBUFFER_COMPLETE;
    if (!t->valid) fail(what, status);
    return t->valid;
}

static bool target_make(struct target *t, int w, int h, const char *what)
{
    *t = (struct target){ .w = w, .h = h };
    glGenTextures(1, &t->texture);
    glBindTexture(GL_TEXTURE_2D, t->texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return attach(t, what);
}

static void target_free(struct target *t)
{
    if (t->fbo) glDeleteFramebuffers(1, &t->fbo);
    if (t->texture) glDeleteTextures(1, &t->texture);
    *t = (struct target){ 0 };
}

static GLuint program;
static GLint u_rect, u_scale;

static void shader_setup(void)
{
    static const char *vertex = "#version 300 es\nuniform vec4 rect; out vec2 uv; void main() { vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);"
                                " uv = p; gl_Position = vec4(rect.xy + p * rect.zw, 0.0, 1.0); }";
    static const char *fragment = "#version 300 es\nprecision highp float; in vec2 uv; uniform sampler2D tex; uniform float scale; out vec4 color;"
                                  " void main() { color = texture(tex, (uv - 0.5) / scale + 0.5); }";
    GLint ok;
    program = glCreateProgram();
    for (int i = 0; i < 2; i++) {
        const GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        glShaderSource(s, 1, i ? &fragment : &vertex, NULL);
        glCompileShader(s);
        glAttachShader(program, s);
    }
    glLinkProgram(program);
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) die("shader");
    u_rect = glGetUniformLocation(program, "rect");
    u_scale = glGetUniformLocation(program, "scale");
}

/* `texture` onto the part [x, x + w) x [y, y + h) (clip space) of the framebuffer, drawn `scale` times as large. */
static void draw(GLuint fbo, int fw, int fh, GLuint texture, float x, float y, float w, float h, float scale)
{
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, fw, fh);
    glUseProgram(program);
    glBindTexture(GL_TEXTURE_2D, texture);
    glUniform4f(u_rect, x, y, w, h);
    glUniform1f(u_scale, scale);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* ---- effect textures ---- */
static GLuint effect_program;
static uint32_t *effect_pixels;

static void effect_setup(void)
{
    static const char *vertex = "#version 300 es\nout vec2 uv; void main() { vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);"
                                " uv = p; gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }";
    static const char *fragment = "#version 300 es\nprecision highp float; in vec2 uv; uniform sampler2D under, over; out vec4 color;"
                                  " void main() { color = texture(under, uv) * 0.0 + texture(over, uv * 0.1); }";
    GLint ok;
    effect_program = glCreateProgram();
    for (int i = 0; i < 2; i++) {
        const GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        glShaderSource(s, 1, i ? &fragment : &vertex, NULL);
        glCompileShader(s);
        glAttachShader(effect_program, s);
    }
    glLinkProgram(effect_program);
    glGetProgramiv(effect_program, GL_LINK_STATUS, &ok);
    if (!ok) die("effect shader");
    glUseProgram(effect_program);
    glUniform1i(glGetUniformLocation(effect_program, "under"), 0);
    glUniform1i(glGetUniformLocation(effect_program, "over"), 1);
    effect_pixels = malloc(1024 * 1024 * 4);
    if (!effect_pixels) die("effect pixels");
}

/* `check`: the drawn pixel must have the uploaded colour. */
static void effect_burst(const struct target *into, GLuint under, int w, int h, bool check)
{
    const int sizes[][2] = { { 162, 791 }, { w, h }, { 512, 512 }, { 900, 400 }, { 640, 360 }, { 1024, 256 }, { 162, 791 }, { w, h } };
    static unsigned round;
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        const uint32_t color = 0xff000000u | (++round * 0x30507u & 0xffffffu);
        const int uw = sizes[i][0] < 1024 ? sizes[i][0] : 1024, uh = sizes[i][1] < 1024 ? sizes[i][1] : 1024;
        GLuint t;
        for (int k = 0; k < uw * uh; k++) effect_pixels[k] = color;
        glActiveTexture(GL_TEXTURE1);
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, sizes[i][0], sizes[i][1], 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, uw, uh, GL_RGBA, GL_UNSIGNED_BYTE, effect_pixels);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glActiveTexture(GL_TEXTURE0);
        glBindFramebuffer(GL_FRAMEBUFFER, into->fbo);
        glViewport(0, 0, into->w, into->h);
        glUseProgram(effect_program);
        glBindTexture(GL_TEXTURE_2D, under);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        if (check) {
            uint32_t got = 0;
            glReadPixels(into->w / 2, into->h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &got);
            if (got != color) fail("effect texture has the wrong colour", got ^ color);
        }
        const GLenum error = glGetError();
        if (error) fail("effect texture", error);
        glDeleteTextures(1, &t);
    }
}

static long available_mib(void)
{
    char line[128];
    long kb = -1;
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof(line), f))
        if (sscanf(line, "MemAvailable: %ld", &kb) == 1) break;
    if (f) fclose(f);
    return kb / 1024;
}

static void clear(GLuint fbo, float r, float g, float b, float a)
{
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glClearColor(r, g, b, a);
    glClear(GL_COLOR_BUFFER_BIT);
}

/* ---- buffers other programs or the display see ---- */
static EGLImageKHR import_fd(int fd, int w, int h, uint32_t stride, uint32_t offset, uint64_t modifier)
{
    const EGLint attributes[] = { EGL_WIDTH, w, EGL_HEIGHT, h, EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_XRGB8888, EGL_DMA_BUF_PLANE0_FD_EXT, fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, (EGLint)offset, EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)stride,
        modifier == DRM_FORMAT_MOD_INVALID ? EGL_NONE : EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (EGLint)(modifier & 0xffffffff),
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, (EGLint)(modifier >> 32), EGL_NONE };
    return create_image(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attributes);
}

static bool image_target(EGLImageKHR image, struct target *t, int w, int h, const char *what)
{
    *t = (struct target){ .w = w, .h = h };
    glGenTextures(1, &t->texture);
    glBindTexture(GL_TEXTURE_2D, t->texture);
    image_texture(GL_TEXTURE_2D, image);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    return attach(t, what);
}

static bool buffer_make(struct buffer *b, int w, int h, uint32_t use, const char *what)
{
    *b = (struct buffer){ .bo = gbm_bo_create(gbm, (uint32_t)w, (uint32_t)h, GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING | use) };
    if (!b->bo) {
        fail(what, (unsigned)errno);
        return false;
    }
    const int fd = gbm_bo_get_fd(b->bo);
    b->image = import_fd(fd, w, h, gbm_bo_get_stride(b->bo), gbm_bo_get_offset(b->bo, 0), gbm_bo_get_modifier(b->bo));
    close(fd);
    if (b->image == EGL_NO_IMAGE_KHR) {
        fail(what, (unsigned)eglGetError());
        return false;
    }
    return image_target(b->image, &b->t, w, h, what);
}

static void buffer_free(struct buffer *b)
{
    target_free(&b->t);
    if (b->image) destroy_image(display, b->image);
    if (b->bo) gbm_bo_destroy(b->bo);
    *b = (struct buffer){ 0 };
}

static void egl_setup(int fd)
{
    static const EGLint config_attributes[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE };
    static const EGLint context_attributes[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
    EGLConfig config;
    EGLint n;
    gbm = gbm_create_device(fd);
    if (!gbm) die("gbm");
    display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL);
    if (!eglInitialize(display, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) || !eglChooseConfig(display, config_attributes, &config, 1, &n) || !n)
        die("egl");
    const EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, context_attributes);
    egl_config = config;
    egl_context = context;
    if (!context || !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) die("context");
    image_texture = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    if (!image_texture || !create_image || !destroy_image) die("no EGL images");
    shader_setup();
}

/* ---- the compositor's other contexts ---- */
static void quick_burst(int n, GLuint under, int w, int h)
{
    static struct { EGLContext context; struct target into; } quick[QUICK_CONTEXTS];
    static const EGLint attributes[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
    const int k = n % QUICK_CONTEXTS;
    const bool made = quick[k].context;
    if (!made) quick[k].context = eglCreateContext(display, egl_config, egl_context, attributes);
    if (!quick[k].context || !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, quick[k].context)) die("quick context");
    if (!made) target_make(&quick[k].into, 64, 64, "quick target");
    effect_burst(&quick[k].into, under, w, h, true);
    draw(quick[k].into.fbo, 64, 64, under, -1.0f, -1.0f, 2.0f, 2.0f, 1.0f);      /* the guest's driver lets go of the last effect texture */
    glFlush();
    if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, egl_context)) die("context");
}

/* ---- idle contexts of a client ---- */
struct idle { EGLContext context; struct target into; GLuint mark; uint32_t color; };

static GLuint plain_texture(int size, uint32_t color)
{
    GLuint t;
    const int part = size < 1024 ? size : 1024;
    for (int k = 0; k < part * part; k++) effect_pixels[k] = color;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, part, part, GL_RGBA, GL_UNSIGNED_BYTE, effect_pixels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return t;
}

static void idle_make(struct idle *c, unsigned n)
{
    static const EGLint attributes[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
    c->context = eglCreateContext(display, egl_config, egl_context, attributes);
    if (!c->context || !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, c->context)) die("idle context");
    c->color = 0xff000000u | (n * 0x1d0b13u + 0x204060u);
    target_make(&c->into, 64, 64, "idle target");
    c->mark = plain_texture(64, c->color);
    glActiveTexture(GL_TEXTURE1);
    GLuint gone = plain_texture(IDLE_SIZE, 0xff00ff00u);
    glActiveTexture(GL_TEXTURE0);
    glViewport(0, 0, 64, 64);
    glUseProgram(effect_program);
    glBindTexture(GL_TEXTURE_2D, c->mark);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDeleteTextures(1, &gone);
    draw(c->into.fbo, 64, 64, c->mark, -1.0f, -1.0f, 2.0f, 2.0f, 1.0f);      /* one texture: the guest's driver lets go of the other */
    if (glGetError()) fail("idle context", 0);
    glFlush();
    if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, egl_context)) die("context");
}

/* Nothing is bound again: the context must have kept its framebuffer, program and texture. */
static void idle_check(struct idle *c)
{
    uint32_t got = 0;
    if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, c->context)) die("idle context");
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &got);
    if (got != c->color) fail("an idle context draws the wrong colour", got ^ c->color);
}

/* ---- a client ---- */
struct handover { int w, h; uint32_t stride, offset; uint64_t modifier; };

static void client(int id, int sock)
{
    static char name[16];
    struct buffer window[2] = { 0 };
    unsigned round = 0;
    snprintf(name, sizeof(name), "client-%d", id);
    who = name;
    const int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (fd < 0) die("render node");
    egl_setup(fd);
    effect_setup();
    static struct idle idle[IDLE_CONTEXTS];
    unsigned nidle = 0;
    srand((unsigned)id + 1);
    char go;
    while (read(sock, &go, 1) == 1) {                    /* one round per compositor frame, as wl_surface.frame paces a program */
        struct target tiles[12];
        const int w = 640 + 64 * (rand() % 20), h = 480 + 64 * (rand() % 10);
        struct buffer *next = &window[round % 2];
        buffer_free(next);
        if (!buffer_make(next, w, h, 0, "shared buffer")) break;
        bool ok = true;
        for (int i = 0; i < 12; i++) {
            ok &= target_make(&tiles[i], 128 + 64 * (rand() % 14), 128 + 64 * (rand() % 14), "tile");
            clear(tiles[i].fbo, 0.2f + 0.06f * (float)i, 0.8f, 0.4f, 1.0f);
        }
        clear(next->t.fbo, 0.1f, 0.3f, 0.9f, 1.0f);
        for (int i = 0; i < 12; i++)
            draw(next->t.fbo, w, h, tiles[i].texture, -1.0f + 0.16f * (float)i, -0.9f, 0.15f, 1.8f, 1.0f);
        for (int i = 0; i < 12; i++) target_free(&tiles[i]);
        const GLenum error = glGetError();
        if (error) fail("gl error", error);
        glFlush();
        if (!ok || error) break;                          /* Chromium's GPU process ends at its first out-of-memory */
        struct handover info = { w, h, gbm_bo_get_stride(next->bo), gbm_bo_get_offset(next->bo, 0), gbm_bo_get_modifier(next->bo) };
        const int dmabuf = gbm_bo_get_fd(next->bo);
        char control[CMSG_SPACE(sizeof(int))] = { 0 };
        struct iovec iov = { &info, sizeof(info) };
        struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &dmabuf, sizeof(int));
        if (sendmsg(sock, &msg, MSG_NOSIGNAL) < 0) break;
        close(dmabuf);
        if (++round % IDLE_EVERY == 0 && nidle < IDLE_CONTEXTS) {
            idle_make(&idle[nidle], nidle);
            nidle++;
        }
    }
    for (unsigned i = 0; i < nidle; i++) idle_check(&idle[i]);
    printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"client-done\",\"rounds\":%u,\"idle_contexts\":%u,\"failures\":%u}\n", now_s(), who, round, nidle, failures);
    fflush(stdout);
    _exit(failures ? 1 : 0);
}

/* The GPU is never idle while this runs: a few small batches are always queued. */
static void busy_client(void)
{
    struct target a, b;
    who = "busy";
    const int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (fd < 0) die("render node");
    egl_setup(fd);
    if (!target_make(&a, 1024, 1024, "busy") || !target_make(&b, 1024, 1024, "busy")) die("busy");
    clear(a.fbo, 0.5f, 0.5f, 0.5f, 1.0f);
    for (unsigned n = 0; getppid() != 1; n++) {
        draw(n & 1 ? a.fbo : b.fbo, 1024, 1024, n & 1 ? b.texture : a.texture, -1.0f, -1.0f, 2.0f, 2.0f, 1.01f);
        glFlush();
        if (n % 4 == 3) glFinish();
    }
    _exit(0);
}

/* ---- the compositor ---- */
struct surface { int sock; pid_t pid; EGLImageKHR image; struct target t; bool asked; };
static struct surface surfaces[MAX_CLIENTS];
static int clients;

static void surface_free(struct surface *s)
{
    target_free(&s->t);
    if (s->image) destroy_image(display, s->image);
    s->image = NULL;
}

/* A client's new buffer, if it sent one: KWin replaces the surface's texture. */
static void surface_update(struct surface *s)
{
    struct handover info;
    char control[CMSG_SPACE(sizeof(int))];
    struct iovec iov = { &info, sizeof(info) };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    int fd;
    if (s->sock < 0) return;
    if (!s->asked) {
        s->asked = send(s->sock, "", 1, MSG_NOSIGNAL) == 1;
        return;
    }
    const ssize_t n = recvmsg(s->sock, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (n < 0 && errno == EAGAIN) return;
    if (n != sizeof(info) || !CMSG_FIRSTHDR(&msg)) {
        close(s->sock);
        s->sock = -1;
        fail("client gone", (unsigned)s->pid);
        return;
    }
    memcpy(&fd, CMSG_DATA(CMSG_FIRSTHDR(&msg)), sizeof(fd));
    surface_free(s);
    s->image = import_fd(fd, info.w, info.h, info.stride, info.offset, info.modifier);
    close(fd);
    if (s->image == EGL_NO_IMAGE_KHR) fail("client buffer import", (unsigned)eglGetError());
    else image_target(s->image, &s->t, info.w, info.h, "client buffer");
    s->asked = send(s->sock, "", 1, MSG_NOSIGNAL) == 1;
}

struct output {
    int w, h;
    struct buffer swap[SWAPCHAIN];
    struct target zoom, blur[BLUR_LEVELS], wallpaper, panel, thumbnail;
};

static bool blur_make(struct output *o)
{
    for (int i = 0; i < BLUR_LEVELS; i++)
        if (!target_make(&o->blur[i], (o->w - 16) >> i, (PANEL_HEIGHT - 16) >> i, "blur")) {
            for (int k = 0; k <= i; k++) target_free(&o->blur[k]);
            return false;
        }
    return true;
}

static void output_paint(struct output *o, struct buffer *back)
{
    /* zoom.cpp paintScreen: the offscreen framebuffer is bound without a look at its state.  The binding of a deleted name makes a new,
     * empty framebuffer in OpenGL ES; every draw into it fails without a word. */
    const GLuint scene = o->zoom.fbo;
    clear(scene, 0.1f, 0.1f, 0.1f, 1.0f);
    draw(scene, o->w, o->h, o->wallpaper.texture, -1.0f, -1.0f, 2.0f, 2.0f, 1.0f);
    for (int i = 0; i < clients; i++)
        if (surfaces[i].t.valid)
            draw(scene, o->w, o->h, surfaces[i].t.texture, -0.9f + 0.4f * (float)i, -0.6f, 0.8f, 1.2f, 1.0f);
    if (o->blur[0].valid || blur_make(o)) {
        for (int i = 1; i < BLUR_LEVELS; i++)
            draw(o->blur[i].fbo, o->blur[i].w, o->blur[i].h, o->blur[i - 1].texture, -1.0f, -1.0f, 2.0f, 2.0f, 1.0f);
        draw(scene, o->w, o->h, o->blur[BLUR_LEVELS - 1].texture, -1.0f, -1.0f, 2.0f, 0.1f, 1.0f);
    }
    draw(scene, o->w, o->h, o->panel.texture, -1.0f, -1.0f, 2.0f, 0.1f, 1.0f);
    clear(back->t.fbo, 0.0f, 0.0f, 0.0f, 0.0f);
    draw(back->t.fbo, o->w, o->h, o->zoom.texture, -1.0f, -1.0f, 2.0f, 2.0f, 1.2f);
    while (glGetError()) { }
}

static void output_free(struct output *o, int fd)
{
    for (int i = 0; i < SWAPCHAIN; i++) {
        if (o->swap[i].fb) drmModeRmFB(fd, o->swap[i].fb);
        buffer_free(&o->swap[i]);
    }
    target_free(&o->zoom);
    target_free(&o->wallpaper);
    target_free(&o->panel);
    target_free(&o->thumbnail);
    for (int i = 0; i < BLUR_LEVELS; i++) target_free(&o->blur[i]);
}

static void output_make(struct output *o, int w, int h, int fd)
{
    *o = (struct output){ .w = w, .h = h };
    for (int i = 0; i < SWAPCHAIN; i++) {
        struct buffer *b = &o->swap[i];
        if (!buffer_make(b, w, h, GBM_BO_USE_SCANOUT, "swapchain")) die("swapchain");
        if (drmModeAddFB(fd, (uint32_t)w, (uint32_t)h, 24, 32, gbm_bo_get_stride(b->bo), gbm_bo_get_handle(b->bo).u32, &b->fb)) die("addfb");
    }
}

static void flipped(int fd, unsigned frame, unsigned sec, unsigned usec, void *data)
{
    (void)fd; (void)frame; (void)sec; (void)usec;
    *(bool *)data = false;
}

/* Share of 256 sample points of the shown buffer that are not black. */
static int lit(const struct buffer *b)
{
    int n = 0;
    glBindFramebuffer(GL_FRAMEBUFFER, b->t.fbo);
    for (int i = 0; i < 256; i++) {
        uint8_t p[4] = { 0 };
        glReadPixels((b->t.w - 1) * (i % 16) / 15, (b->t.h - 1) * (i / 16) / 15, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
        n += p[0] || p[1] || p[2];
    }
    return n * 100 / 256;
}

int main(int argc, char **argv)
{
    int switches = 20, frames = 30;
    clients = 2;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--switches")) switches = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--frames")) frames = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--clients")) clients = atoi(argv[i + 1]);
        else return 2;
    }
    if (clients < 0 || clients > MAX_CLIENTS || frames < 1) return 2;
    signal(SIGPIPE, SIG_IGN);
    for (int i = 0; i < clients; i++) {
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) die("socketpair");
        const pid_t pid = fork();
        if (!pid) {
            close(pair[0]);
            client(i, pair[1]);
        }
        close(pair[1]);
        surfaces[i] = (struct surface){ .sock = pair[0], .pid = pid };
    }
    const pid_t busy = fork();
    if (!busy) busy_client();

    const int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) die("card0");
    drmModeRes *res = drmModeGetResources(fd);
    drmModeConnector *connector = NULL;
    for (int i = 0; res && i < res->count_connectors; i++) {
        connector = drmModeGetConnector(fd, res->connectors[i]);
        if (connector && connector->connection == DRM_MODE_CONNECTED && connector->count_modes) break;
        drmModeFreeConnector(connector);
        connector = NULL;
    }
    if (!connector || !res->count_crtcs) die("no display");
    drmModeModeInfo modes[2] = { connector->modes[0], connector->modes[0] };
    bool found = false;
    for (int i = 0; i < connector->count_modes; i++)
        if (connector->modes[i].hdisplay == 1920 && connector->modes[i].vdisplay == 1080) {
            modes[1] = connector->modes[i];
            found = true;
            break;
        }
    if (!found) die("no 1920x1080 mode");
    egl_setup(fd);
    printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"start\",\"renderer\":\"%s\",\"display\":\"%ux%u\"}\n", now_s(), who,
           (const char *)glGetString(GL_RENDERER), modes[0].hdisplay, modes[0].vdisplay);

    struct output output = { 0 };
    unsigned black = 0;
    struct target held;
    effect_setup();
    if (target_make(&held, HELD_W, HELD_H, "held")) clear(held.fbo, 0.5f, 0.5f, 0.5f, 1.0f);
    target_free(&held);
    glFinish();
    for (int n = 0; n <= switches; n++) {
        const drmModeModeInfo *mode = &modes[n % 2];
        const double begun = now_s();
        const unsigned before = failures;
        /* the new scanout buffers come first, the old ones go once the new mode is set */
        struct output old = output;
        output_make(&output, mode->hdisplay, mode->vdisplay, fd);
        if (drmModeSetCrtc(fd, res->crtcs[0], output.swap[0].fb, 0, 0, &connector->connector_id, 1, (drmModeModeInfo *)mode)) die("setcrtc");
        output_free(&old, fd);
        target_make(&output.wallpaper, output.w, output.h, "wallpaper");
        clear(output.wallpaper.fbo, 0.2f, 0.4f, 0.6f, 1.0f);
        target_make(&output.panel, output.w, PANEL_HEIGHT, "panel");
        clear(output.panel.fbo, 0.9f, 0.9f, 0.9f, 1.0f);
        target_make(&output.thumbnail, 64, 64, "thumbnail");
        target_make(&output.zoom, output.w, output.h, "zoom");
        struct buffer *shown = NULL;
        for (int f = 0; f < frames; f++) {
            struct buffer *back = &output.swap[(f + 1) % SWAPCHAIN];
            bool pending = true;
            for (int i = 0; i < clients; i++) surface_update(&surfaces[i]);
            if (f % EFFECT_EVERY == EFFECT_EVERY - 1) effect_burst(&output.thumbnail, output.panel.texture, output.w, output.h, f + EFFECT_EVERY >= frames);
            if (f == EFFECT_EVERY) quick_burst(n, output.panel.texture, output.w, output.h);
            output_paint(&output, back);
            glFlush();
            if (drmModePageFlip(fd, res->crtcs[0], back->fb, DRM_MODE_PAGE_FLIP_EVENT, &pending)) die("flip");
            drmEventContext events = { .version = 2, .page_flip_handler = flipped };
            while (pending) {
                struct pollfd p = { .fd = fd, .events = POLLIN };
                if (poll(&p, 1, 20000) != 1) die("flip timeout");
                drmHandleEvent(fd, &events);
            }
            shown = back;
        }
        const int share = lit(shown);
        black += share == 0;
        printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"mode\",\"n\":%d,\"size\":\"%dx%d\",\"lit_percent\":%d,\"zoom_valid\":%s,\"failures\":%u,\"available_mib\":%ld,\"seconds\":%.2f}\n",
               now_s(), who, n, output.w, output.h, share, output.zoom.valid ? "true" : "false", failures - before, available_mib(), now_s() - begun);
        fflush(stdout);
    }
    kill(busy, SIGKILL);
    waitpid(busy, NULL, 0);
    for (int i = 0; i < clients; i++)                    /* all of them first: a client has the sockets of those forked before it, too */
        if (surfaces[i].sock >= 0) shutdown(surfaces[i].sock, SHUT_RDWR);
    for (int i = 0; i < clients; i++) {
        int status = 0;
        waitpid(surfaces[i].pid, &status, 0);
        failures += status != 0;
    }
    printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"done\",\"modes\":%d,\"black\":%u,\"failures\":%u}\n", now_s(), who, switches + 1, black, failures);
    return black || failures ? 1 : 0;
}
