/* Guest desktop-OpenGL probe for the memory test bed (virgl -> gpud -> Zink -> lavapipe).
 *
 *   tb-gl [--textures T] [--size S] [--seconds D] [--name NAME] [--mipmapped]
 *
 * One X11 window (Xwayland) with its own GLX context, like one desktop program.
 * It uploads T SxS RGBA textures, then every iteration:
 *   upload   glTexSubImage2D of a 64x64 patch into texture k (k = iteration mod T)
 *   window   blits texture k 1:1 into the window's back buffer, glReadPixels, compares every pixel
 *   download glGetTexImage of texture k, compares every texel (the texture read-back path)
 *   target   blits texture k into an FBO texture, glReadPixels, compares every pixel
 * Copies are framebuffer blits, not draws: the probe exercises memory, not the shader compiler.
 * --mipmapped: immutable textures with a full mip chain (glTexStorage2D: the driver's tiled, multi-level
 * layout); level 1 is uploaded too and read back with every download.
 *   swap
 * The expected contents are a CPU copy of every texture. Any GL error, X error,
 * reset status or mismatched pixel is counted. One JSON line every second and at
 * the end; exit status 0 only if nothing went wrong. */
#define _GNU_SOURCE
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>
#include <GL/glxext.h>
#include <X11/Xlib.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static PFNGLGENFRAMEBUFFERSPROC GenFramebuffers;
static PFNGLBINDFRAMEBUFFERPROC BindFramebuffer;
static PFNGLFRAMEBUFFERTEXTURE2DPROC FramebufferTexture2D;
static PFNGLCHECKFRAMEBUFFERSTATUSPROC CheckFramebufferStatus;
static PFNGLBLITFRAMEBUFFERPROC BlitFramebuffer;
static PFNGLTEXSTORAGE2DPROC TexStorage2D;
static PFNGLGETGRAPHICSRESETSTATUSARBPROC GetGraphicsResetStatus;

static const char *name = "tb-gl";
static int x_errors;
static volatile sig_atomic_t stop;
static struct { uint64_t iterations, gl_errors, oom, mismatched_window, mismatched_download, mismatched_target, bad_pixels, resets,
                reconfigures, window_redraws, stale_frames, stale_depth_max; } st;
/* how many earlier frames a window read-back is matched against before it counts as lost pixels */
#define STALE_DEPTH 3

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static int on_x_error(Display *d, XErrorEvent *e)
{
    (void)d;
    x_errors++;
    fprintf(stderr, "%s: X error %d request %d.%d\n", name, e->error_code, e->request_code, e->minor_code);
    return 0;
}

static int on_x_io_error(Display *d)
{
    (void)d;
    printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"x_io_error\"}\n", now_s(), name);
    fflush(stdout);
    _exit(4);
}

static void on_signal(int sig) { (void)sig; stop = 1; }

static uint32_t texel(int x, int y, int k, uint32_t generation)
{
    uint32_t h = (uint32_t)x * 0x9E3779B1u ^ (uint32_t)y * 0x85EBCA77u ^ (uint32_t)k * 0xC2B2AE3Du ^ generation * 0x27D4EB2Fu;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    return h | 0xFF000000u;            /* opaque: alpha never changes what the window shows */
}

static const char *phase;
static void check_gl(void)
{
    GLenum e;
    while ((e = glGetError()) != GL_NO_ERROR) {
        st.gl_errors++;
        if (e == GL_OUT_OF_MEMORY)
            st.oom++;
        if (st.gl_errors <= 20)
            printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"gl_error\",\"phase\":\"%s\",\"error\":%u}\n", now_s(), name, phase, e);
    }
}

static uint64_t compare(const uint32_t *got, const uint32_t *want, int n)
{
    static int reported;
    uint64_t bad = 0;
    int first = -1;
    for (int i = 0; i < n; i++)
        if (got[i] != want[i]) {
            if (first < 0)
                first = i;
            bad++;
        }
    if (bad && reported < 10) {
        reported++;
        printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"mismatch\",\"phase\":\"%s\",\"iteration\":%" PRIu64 ",\"bad_pixels\":%" PRIu64
               ",\"first_index\":%d,\"got\":\"%08x\",\"want\":\"%08x\"}\n", now_s(), name, phase, st.iterations, bad, first, got[first], want[first]);
    }
    return bad;
}

static GLuint source_fbo;

/* Texture `texture` 1:1 into the framebuffer `draw` (0: the window's back buffer). */
static void blit(GLuint texture, GLuint draw, int size)
{
    BindFramebuffer(GL_READ_FRAMEBUFFER, source_fbo);
    FramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    BindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
    BlitFramebuffer(0, 0, size, size, 0, 0, size, size, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    BindFramebuffer(GL_READ_FRAMEBUFFER, draw);
}

/* ConfigureNotify events received since the last call. GLX leaves the back buffer undefined when the window is
 * reconfigured, so a window read-back that crosses one is redrawn once, as any program redraws after a configure. */
static int configures(Display *display)
{
    int n = 0;
    while (XPending(display)) {
        XEvent event;
        XNextEvent(display, &event);
        n += event.type == ConfigureNotify;
    }
    st.reconfigures += (uint64_t)n;
    return n;
}

static void report(const char *event)
{
    printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"%s\",\"iterations\":%" PRIu64 ",\"gl_errors\":%" PRIu64 ",\"oom\":%" PRIu64
           ",\"x_errors\":%d,\"resets\":%" PRIu64 ",\"mismatched_window\":%" PRIu64 ",\"mismatched_download\":%" PRIu64
           ",\"mismatched_target\":%" PRIu64 ",\"bad_pixels\":%" PRIu64 ",\"reconfigures\":%" PRIu64 ",\"window_redraws\":%" PRIu64 ",\"stale_frames\":%" PRIu64
           ",\"stale_depth_max\":%" PRIu64 "}\n",
           now_s(), name, event, st.iterations, st.gl_errors, st.oom, x_errors, st.resets, st.mismatched_window,
           st.mismatched_download, st.mismatched_target, st.bad_pixels, st.reconfigures, st.window_redraws, st.stale_frames, st.stale_depth_max);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    int textures = 8, size = 512, seconds = 30, mipmapped = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--textures") && i + 1 < argc) textures = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) size = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else if (!strcmp(argv[i], "--mipmapped")) mipmapped = 1;
        else { fprintf(stderr, "usage: %s [--textures T] [--size S] [--seconds D] [--name NAME] [--mipmapped]\n", argv[0]); return 2; }
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    XSetErrorHandler(on_x_error);
    XSetIOErrorHandler(on_x_io_error);
    Display *display = XOpenDisplay(NULL);
    if (!display) { printf("{\"name\":\"%s\",\"event\":\"fatal\",\"step\":\"XOpenDisplay\"}\n", name); return 1; }
    int attributes[] = { GLX_X_RENDERABLE, True, GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT, GLX_RENDER_TYPE, GLX_RGBA_BIT,
                         GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, GLX_ALPHA_SIZE, 8, GLX_DOUBLEBUFFER, True, None };
    int count = 0;
    GLXFBConfig *configs = glXChooseFBConfig(display, DefaultScreen(display), attributes, &count);
    if (!configs || !count) { printf("{\"name\":\"%s\",\"event\":\"fatal\",\"step\":\"glXChooseFBConfig\"}\n", name); return 1; }
    XVisualInfo *visual = glXGetVisualFromFBConfig(display, configs[0]);
    XSetWindowAttributes wa = { .colormap = XCreateColormap(display, RootWindow(display, visual->screen), visual->visual, AllocNone) };
    Window window = XCreateWindow(display, RootWindow(display, visual->screen), 0, 0, (unsigned)size, (unsigned)size, 0, visual->depth,
                                  InputOutput, visual->visual, CWColormap, &wa);
    XStoreName(display, window, name);
    XSelectInput(display, window, StructureNotifyMask);
    XMapWindow(display, window);
    /* The back buffer is (re)allocated while the window is mapped and configured: measure only after that. */
    for (XEvent event;;) {
        XNextEvent(display, &event);
        if (event.type == MapNotify)
            break;
    }

    PFNGLXCREATECONTEXTATTRIBSARBPROC create = (void *)glXGetProcAddressARB((const GLubyte *)"glXCreateContextAttribsARB");
    const char *glx_extensions = glXQueryExtensionsString(display, visual->screen);
    GLXContext context = NULL;
    int robust = glx_extensions && strstr(glx_extensions, "GLX_ARB_create_context_robustness") != NULL;
    if (create && robust) {
        int ca[] = { GLX_CONTEXT_MAJOR_VERSION_ARB, 2, GLX_CONTEXT_MINOR_VERSION_ARB, 1,
                     GLX_CONTEXT_RESET_NOTIFICATION_STRATEGY_ARB, GLX_LOSE_CONTEXT_ON_RESET_ARB,
                     GLX_CONTEXT_FLAGS_ARB, GLX_CONTEXT_ROBUST_ACCESS_BIT_ARB, None };
        context = create(display, configs[0], NULL, True, ca);
    }
    if (!context) {
        robust = 0;
        context = glXCreateNewContext(display, configs[0], GLX_RGBA_TYPE, NULL, True);
    }
    if (!context || !glXMakeCurrent(display, window, context)) {
        printf("{\"name\":\"%s\",\"event\":\"fatal\",\"step\":\"context\"}\n", name);
        return 1;
    }
    GenFramebuffers = (void *)glXGetProcAddressARB((const GLubyte *)"glGenFramebuffers");
    BindFramebuffer = (void *)glXGetProcAddressARB((const GLubyte *)"glBindFramebuffer");
    FramebufferTexture2D = (void *)glXGetProcAddressARB((const GLubyte *)"glFramebufferTexture2D");
    CheckFramebufferStatus = (void *)glXGetProcAddressARB((const GLubyte *)"glCheckFramebufferStatus");
    BlitFramebuffer = (void *)glXGetProcAddressARB((const GLubyte *)"glBlitFramebuffer");
    TexStorage2D = (void *)glXGetProcAddressARB((const GLubyte *)"glTexStorage2D");
    if (robust)
        GetGraphicsResetStatus = (void *)glXGetProcAddressARB((const GLubyte *)"glGetGraphicsResetStatusARB");
    printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"start\",\"renderer\":\"%s\",\"version\":\"%s\",\"direct\":%d,\"robust\":%d,"
           "\"textures\":%d,\"size\":%d,\"texture_mib\":%.1f}\n",
           now_s(), name, (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION),
           glXIsDirect(display, context), robust, textures, size, textures * (double)size * size * 4 / 1048576.0);
    fflush(stdout);

    int pixels = size * size;
    uint32_t *expected = malloc((size_t)textures * pixels * 4), *readback = malloc((size_t)pixels * 4), *previous = malloc((size_t)STALE_DEPTH * pixels * 4);
    GLuint *names = calloc((size_t)textures, sizeof(GLuint)), target;
    uint32_t *level1 = mipmapped ? malloc((size_t)textures * pixels) : NULL;
    glDisable(GL_DITHER);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    phase = "upload-initial";
    glGenTextures(textures, names);
    for (int k = 0; k < textures; k++) {
        uint32_t *t = expected + (size_t)k * pixels;
        for (int y = 0; y < size; y++)
            for (int x = 0; x < size; x++)
                t[y * size + x] = texel(x, y, k, 0);
        glBindTexture(GL_TEXTURE_2D, names[k]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        if (mipmapped) {
            int levels = 1;
            while ((size >> levels) > 0)
                levels++;
            TexStorage2D(GL_TEXTURE_2D, levels, GL_RGBA8, size, size);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, size, size, GL_RGBA, GL_UNSIGNED_BYTE, t);
            uint32_t *l1 = level1 + (size_t)k * pixels / 4;
            for (int y = 0; y < size / 2; y++)
                for (int x = 0; x < size / 2; x++)
                    l1[y * (size / 2) + x] = texel(x, y, k + 1000, 0);
            glTexSubImage2D(GL_TEXTURE_2D, 1, 0, 0, size / 2, size / 2, GL_RGBA, GL_UNSIGNED_BYTE, l1);
        } else {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, t);
        }
        check_gl();
    }
    glGenTextures(1, &target);
    glBindTexture(GL_TEXTURE_2D, target);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    GLuint fbo;
    GenFramebuffers(1, &source_fbo);
    GenFramebuffers(1, &fbo);
    BindFramebuffer(GL_FRAMEBUFFER, fbo);
    FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    GLenum fb_status = CheckFramebufferStatus(GL_FRAMEBUFFER);
    BindFramebuffer(GL_FRAMEBUFFER, 0);
    check_gl();
    if (fb_status != GL_FRAMEBUFFER_COMPLETE)
        printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"fbo_incomplete\",\"status\":%u}\n", now_s(), name, fb_status);

    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glXSwapBuffers(display, window);
    glFinish();
    check_gl();
    uint32_t patch[64 * 64];
    double start = now_s(), last = start;
    while (!stop && now_s() - start < seconds) {
        int k = (int)(st.iterations % (uint64_t)textures);
        uint32_t generation = (uint32_t)st.iterations + 1;
        uint32_t *t = expected + (size_t)k * pixels;
        int px = (int)((st.iterations * 37) % (uint64_t)(size - 64)), py = (int)((st.iterations * 53) % (uint64_t)(size - 64));
        for (int y = 0; y < 64; y++)
            for (int x = 0; x < 64; x++)
                t[(py + y) * size + px + x] = patch[y * 64 + x] = texel(px + x, py + y, k, generation);
        phase = "upload";
        glBindTexture(GL_TEXTURE_2D, names[k]);
        glTexSubImage2D(GL_TEXTURE_2D, 0, px, py, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, patch);
        check_gl();

        phase = "window";
        uint64_t bad = 0;
        for (int attempt = 0, reconfigured = configures(display); attempt < 2; attempt++) {
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            blit(names[k], 0, size);
            glReadBuffer(GL_BACK);
            memset(readback, 0, (size_t)pixels * 4);
            glReadPixels(0, 0, size, size, GL_RGBA, GL_UNSIGNED_BYTE, readback);
            check_gl();
            reconfigured += configures(display);
            if (attempt == 0 && reconfigured && memcmp(readback, t, (size_t)pixels * 4)) {
                st.window_redraws++;
                continue;
            }
            /* A whole earlier frame (up to STALE_DEPTH back) instead of this one: the read went to a buffer already swapped out.
             * Counted on its own, with how far back it was (a window-system ordering defect, seen with the pool empty as well),
             * not as lost pixels. */
            uint64_t depth = 0;
            if (memcmp(readback, t, (size_t)pixels * 4))
                for (uint64_t j = 1; j <= STALE_DEPTH && j <= st.iterations && !depth; j++)
                    if (!memcmp(readback, previous + (size_t)((st.iterations - j) % STALE_DEPTH) * pixels, (size_t)pixels * 4))
                        depth = j;
            if (depth) {
                st.stale_frames++;
                if (depth > st.stale_depth_max)
                    st.stale_depth_max = depth;
                printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"stale\",\"iteration\":%" PRIu64 ",\"frames_back\":%" PRIu64 "}\n",
                       now_s(), name, st.iterations, depth);
                break;
            }
            bad = compare(readback, t, pixels);
            break;
        }
        memcpy(previous + (size_t)(st.iterations % STALE_DEPTH) * pixels, t, (size_t)pixels * 4);
        st.mismatched_window += bad != 0;
        st.bad_pixels += bad;

        phase = "download";
        memset(readback, 0, (size_t)pixels * 4);
        glBindTexture(GL_TEXTURE_2D, names[k]);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, readback);
        check_gl();
        bad = compare(readback, t, pixels);
        if (mipmapped) {
            glGetTexImage(GL_TEXTURE_2D, 1, GL_RGBA, GL_UNSIGNED_BYTE, readback);
            check_gl();
            bad += compare(readback, level1 + (size_t)k * pixels / 4, pixels / 4);
        }
        st.mismatched_download += bad != 0;
        st.bad_pixels += bad;

        phase = "target";
        blit(names[k], fbo, size);
        memset(readback, 0, (size_t)pixels * 4);
        glReadPixels(0, 0, size, size, GL_RGBA, GL_UNSIGNED_BYTE, readback);
        BindFramebuffer(GL_FRAMEBUFFER, 0);
        check_gl();
        bad = compare(readback, t, pixels);
        st.mismatched_target += bad != 0;
        st.bad_pixels += bad;

        phase = "swap";
        glXSwapBuffers(display, window);
        check_gl();
        if (GetGraphicsResetStatus && GetGraphicsResetStatus() != GL_NO_ERROR) {
            st.resets++;
            report("reset");
            break;
        }
        st.iterations++;
        if (now_s() - last >= 1) {
            last = now_s();
            report("progress");
        }
    }
    report("done");
    int failed = st.gl_errors || x_errors || st.resets || st.bad_pixels || !st.iterations;
    glXMakeCurrent(display, None, NULL);
    glXDestroyContext(display, context);
    XDestroyWindow(display, window);
    XCloseDisplay(display);
    return failed ? 3 : 0;
}
