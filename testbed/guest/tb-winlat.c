/* Guest window-latency probe for the memory test bed (design R3/R5: a window buffer must come quickly while a game is at its limit).
 *
 *   tb-winlat [--seconds D] [--name NAME]
 *
 * One GLX window that keeps resizing between 960x540 and 1919x1042 (new window-sized buffers every time) and, every cycle, also
 * creates and fills a 1919x1042 RGBA texture (a window-sized shared buffer) and deletes it. Timed per cycle:
 *   resize   XResizeWindow -> ConfigureNotify -> clear, swap, glFinish (the frame at the new size is done)
 *   texture  glTexImage2D with its pixels + glFinish
 *   timer    how late a 1 ms sleep wakes (the program's own scheduling under memory pressure)
 * JSON line every second (max of the second) and at the end (count, p50, p99, max of each, errors). */
#define _GNU_SOURCE
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_SAMPLES 100000

static const char *name = "tb-winlat";
static volatile sig_atomic_t stop;
static double resize_ms[MAX_SAMPLES], texture_ms[MAX_SAMPLES], timer_ms[MAX_SAMPLES];
static int samples, gl_errors, oom, configure_timeouts;

static void on_signal(int sig) { (void)sig; stop = 1; }

static double mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static int cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static double pct(double *v, int n, double p)
{
    if (!n)
        return 0;
    qsort(v, (size_t)n, sizeof(*v), cmp);
    return v[(int)((n - 1) * p)];
}

static void check_gl(void)
{
    for (GLenum e; (e = glGetError()) != GL_NO_ERROR;) {
        gl_errors++;
        oom += e == GL_OUT_OF_MEMORY;
    }
}

int main(int argc, char **argv)
{
    int seconds = 60;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else { fprintf(stderr, "usage: %s [--seconds D] [--name NAME]\n", argv[0]); return 2; }
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    Display *display = XOpenDisplay(NULL);
    if (!display) { printf("{\"name\":\"%s\",\"event\":\"fatal\",\"step\":\"XOpenDisplay\"}\n", name); return 1; }
    int attributes[] = { GLX_X_RENDERABLE, True, GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT, GLX_RENDER_TYPE, GLX_RGBA_BIT, GLX_RED_SIZE, 8,
                         GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, GLX_DOUBLEBUFFER, True, None };
    int count = 0;
    GLXFBConfig *configs = glXChooseFBConfig(display, DefaultScreen(display), attributes, &count);
    if (!configs || !count) { printf("{\"name\":\"%s\",\"event\":\"fatal\",\"step\":\"glXChooseFBConfig\"}\n", name); return 1; }
    XVisualInfo *visual = glXGetVisualFromFBConfig(display, configs[0]);
    XSetWindowAttributes wa = { .colormap = XCreateColormap(display, RootWindow(display, visual->screen), visual->visual, AllocNone) };
    Window window = XCreateWindow(display, RootWindow(display, visual->screen), 0, 0, 960, 540, 0, visual->depth, InputOutput,
                                  visual->visual, CWColormap, &wa);
    XStoreName(display, window, name);
    XSelectInput(display, window, StructureNotifyMask);
    XMapWindow(display, window);
    for (XEvent event;;) {
        XNextEvent(display, &event);
        if (event.type == MapNotify)
            break;
    }
    GLXContext context = glXCreateNewContext(display, configs[0], GLX_RGBA_TYPE, NULL, True);
    if (!context || !glXMakeCurrent(display, window, context)) {
        printf("{\"name\":\"%s\",\"event\":\"fatal\",\"step\":\"context\"}\n", name);
        return 1;
    }
    printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"start\",\"renderer\":\"%s\"}\n", now_s(), name, (const char *)glGetString(GL_RENDERER));
    fflush(stdout);
    const int tw = 1919, th = 1042;
    uint32_t *pixels = malloc((size_t)tw * th * 4);
    for (int i = 0; i < tw * th; i++)
        pixels[i] = 0xff000000u | (uint32_t)i * 2654435761u;
    double start = mono_ms(), second = start, max_resize = 0, max_texture = 0, max_timer = 0;
    int big = 1;
    while (!stop && mono_ms() - start < seconds * 1e3 && samples < MAX_SAMPLES) {
        /* resize */
        int w = big ? 1919 : 960, h = big ? 1042 : 540;
        double t0 = mono_ms();
        XResizeWindow(display, window, (unsigned)w, (unsigned)h);
        XFlush(display);
        /* The window manager may refuse or delay the size: wait at most 2 s, then count it. */
        int configured = 0;
        while (!configured && mono_ms() - t0 < 2000) {
            if (!XPending(display)) {
                usleep(200);
                continue;
            }
            XEvent event;
            XNextEvent(display, &event);
            configured = event.type == ConfigureNotify && event.xconfigure.width == w && event.xconfigure.height == h;
        }
        configure_timeouts += !configured;
        glViewport(0, 0, w, h);
        glClearColor(big ? 0.2f : 0.7f, 0.4f, 0.6f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glXSwapBuffers(display, window);
        glFinish();
        check_gl();
        resize_ms[samples] = mono_ms() - t0;
        big = !big;
        /* a window-sized texture */
        t0 = mono_ms();
        GLuint texture;
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        glFinish();
        check_gl();
        glDeleteTextures(1, &texture);
        texture_ms[samples] = mono_ms() - t0;
        /* timer */
        t0 = mono_ms();
        usleep(1000);
        timer_ms[samples] = mono_ms() - t0 - 1.0;
        if (resize_ms[samples] > max_resize) max_resize = resize_ms[samples];
        if (texture_ms[samples] > max_texture) max_texture = texture_ms[samples];
        if (timer_ms[samples] > max_timer) max_timer = timer_ms[samples];
        samples++;
        if (mono_ms() - second >= 1000) {
            printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"progress\",\"cycles\":%d,\"max_resize_ms\":%.1f,\"max_texture_ms\":%.1f,"
                   "\"max_timer_late_ms\":%.1f,\"gl_errors\":%d,\"oom\":%d}\n",
                   now_s(), name, samples, max_resize, max_texture, max_timer, gl_errors, oom);
            fflush(stdout);
            second = mono_ms();
            max_resize = max_texture = max_timer = 0;
        }
    }
    double r50 = pct(resize_ms, samples, .5), r99 = pct(resize_ms, samples, .99), rmax = pct(resize_ms, samples, 1);
    double t50 = pct(texture_ms, samples, .5), t99 = pct(texture_ms, samples, .99), tmax = pct(texture_ms, samples, 1);
    double m50 = pct(timer_ms, samples, .5), m99 = pct(timer_ms, samples, .99), mmax = pct(timer_ms, samples, 1);
    printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"done\",\"cycles\":%d,\"resize_ms\":[%.1f,%.1f,%.1f],\"texture_ms\":[%.1f,%.1f,%.1f],"
           "\"timer_late_ms\":[%.1f,%.1f,%.1f],\"gl_errors\":%d,\"oom\":%d,\"configure_timeouts\":%d}\n",
           now_s(), name, samples, r50, r99, rmax, t50, t99, tmax, m50, m99, mmax, gl_errors, oom, configure_timeouts);
    glXMakeCurrent(display, None, NULL);
    glXDestroyContext(display, context);
    XCloseDisplay(display);
    return gl_errors || !samples ? 3 : 0;
}
