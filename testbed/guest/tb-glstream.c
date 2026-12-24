/* Guest OpenGL probe for the memory test bed: does Zink leave a resource's guest storage behind (review RvDesktopGl #9)?
 *
 *   tb-glstream [--buffers N] [--textures T] [--seconds D]
 *
 * Creates N 4 MiB buffers and T 1024x1024 RGBA textures (all big enough for guest storage), then for D seconds
 * overwrites every buffer while the GPU is still copying out of it (glCopyBufferSubData, then glBufferSubData of the
 * whole buffer: the case where Zink replaces a busy buffer's memory) and uses every texture in a new way once (as a
 * render target: Zink adds a bind and may re-create the image). Contents are checked with glGetBufferSubData.
 * Events: created (all resources exist), streaming (the overwrite loop starts), done. The host side (pool layer) and
 * the guest side (MemAvailable) of each phase are compared outside. */
#define _GNU_SOURCE
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BUFFER_BYTES (4u << 20)
#define TEX 1024

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

#define PROC(type, name) type name = (type)glXGetProcAddressARB((const GLubyte *)#name)

int main(int argc, char **argv)
{
    int buffers = 32, textures = 16, seconds = 30;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--buffers") && i + 1 < argc) buffers = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--textures") && i + 1 < argc) textures = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else { fprintf(stderr, "usage: %s [--buffers N] [--textures T] [--seconds D]\n", argv[0]); return 2; }
    }
    Display *display = XOpenDisplay(NULL);
    if (!display) { printf("{\"event\":\"fatal\",\"step\":\"XOpenDisplay\"}\n"); return 1; }
    int attributes[] = { GLX_X_RENDERABLE, True, GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT, GLX_RENDER_TYPE, GLX_RGBA_BIT, GLX_RED_SIZE, 8,
                         GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, GLX_DOUBLEBUFFER, True, None };
    int count = 0;
    GLXFBConfig *configs = glXChooseFBConfig(display, DefaultScreen(display), attributes, &count);
    if (!configs || !count) { printf("{\"event\":\"fatal\",\"step\":\"glXChooseFBConfig\"}\n"); return 1; }
    XVisualInfo *visual = glXGetVisualFromFBConfig(display, configs[0]);
    XSetWindowAttributes wa = { .colormap = XCreateColormap(display, RootWindow(display, visual->screen), visual->visual, AllocNone) };
    Window window = XCreateWindow(display, RootWindow(display, visual->screen), 0, 0, 64, 64, 0, visual->depth, InputOutput,
                                  visual->visual, CWColormap, &wa);
    XMapWindow(display, window);
    XSync(display, False);
    GLXContext context = glXCreateNewContext(display, configs[0], GLX_RGBA_TYPE, NULL, True);
    if (!context || !glXMakeCurrent(display, window, context)) { printf("{\"event\":\"fatal\",\"step\":\"context\"}\n"); return 1; }
    PROC(PFNGLGENBUFFERSPROC, glGenBuffers);
    PROC(PFNGLBINDBUFFERPROC, glBindBuffer);
    PROC(PFNGLBUFFERDATAPROC, glBufferData);
    PROC(PFNGLBUFFERSUBDATAPROC, glBufferSubData);
    PROC(PFNGLGETBUFFERSUBDATAPROC, glGetBufferSubData);
    PROC(PFNGLCOPYBUFFERSUBDATAPROC, glCopyBufferSubData);
    PROC(PFNGLDELETEBUFFERSPROC, glDeleteBuffers);
    PROC(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers);
    PROC(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer);
    PROC(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D);

    uint32_t *data = malloc(BUFFER_BYTES), *check = malloc(BUFFER_BYTES);
    GLuint *names = calloc((size_t)buffers, sizeof(GLuint)), *tex = calloc((size_t)textures, sizeof(GLuint)), fbo;
    glGenBuffers(buffers, names);
    for (int i = 0; i < buffers; i++) {
        for (uint32_t w = 0; w < BUFFER_BYTES / 4; w++)
            data[w] = (uint32_t)i * 0x01000193u ^ w;
        glBindBuffer(GL_COPY_READ_BUFFER, names[i]);
        glBufferData(GL_COPY_READ_BUFFER, BUFFER_BYTES, data, GL_DYNAMIC_DRAW);
    }
    glGenTextures(textures, tex);
    for (int i = 0; i < textures; i++) {
        glBindTexture(GL_TEXTURE_2D, tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, TEX, TEX, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    }
    glFinish();
    int errors = glGetError() != GL_NO_ERROR;
    printf("{\"t\":%.3f,\"event\":\"created\",\"buffers_mib\":%d,\"textures_mib\":%d}\n", now_s(), buffers * 4, textures * 4);
    fflush(stdout);
    sleep(5);
    printf("{\"t\":%.3f,\"event\":\"streaming\"}\n", now_s());
    fflush(stdout);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    for (int i = 0; i < textures; i++) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[i], 0);
        glClearColor(i / 16.0f, 0.5f, 0.25f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    uint64_t rounds = 0, bad = 0;
    double end = now_s() + seconds;
    while (now_s() < end) {
        for (int i = 0; i < buffers; i++) {
            int next = (i + 1) % buffers;
            glBindBuffer(GL_COPY_READ_BUFFER, names[i]);
            glBindBuffer(GL_COPY_WRITE_BUFFER, names[next]);
            glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, BUFFER_BYTES / 2, BUFFER_BYTES / 4);
            for (uint32_t w = 0; w < BUFFER_BYTES / 4; w += 1024)
                data[w] = (uint32_t)rounds * 31u + (uint32_t)i;
            glBufferSubData(GL_COPY_READ_BUFFER, 0, BUFFER_BYTES, data);     /* the whole buffer, while the copy may still read it */
        }
        rounds++;
        glBindBuffer(GL_COPY_READ_BUFFER, names[buffers - 1]);     /* written last this round: holds `data` exactly */
        glGetBufferSubData(GL_COPY_READ_BUFFER, 0, BUFFER_BYTES, check);
        if (memcmp(check, data, BUFFER_BYTES))
            bad++;
        errors += glGetError() != GL_NO_ERROR;
    }
    glFinish();
    printf("{\"t\":%.3f,\"event\":\"done\",\"rounds\":%" PRIu64 ",\"bad_reads\":%" PRIu64 ",\"gl_errors\":%d}\n", now_s(), rounds, bad, errors);
    fflush(stdout);
    glDeleteBuffers(buffers, names);
    glDeleteTextures(textures, tex);
    glXMakeCurrent(display, None, NULL);
    glXDestroyContext(display, context);
    XCloseDisplay(display);
    return bad || errors ? 3 : 0;
}
