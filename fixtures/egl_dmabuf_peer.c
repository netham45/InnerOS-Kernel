/*
 * egl_dmabuf_peer.c - a GL consumer of Venus dma-bufs: the peer of `vk_dmabuf_xproc --send SOCKET` that imports what a Vulkan client (stock Venus) exported into an EGL context of the
 * STOCK default driver (no environment: whatever Mesa picks for the DRM node, llvmpipe/kms_swrast on a Venus-only virtio-gpu), the way a compositor (KWin) imports a client's buffer.
 *
 *   egl_dmabuf_peer SOCKET [NODE [PATTERN]]   NODE default /dev/dri/card0 (GBM device node); PATTERN: the exporter's image-0 pattern number (3, or 6 with VK_XPROC_GPUFILL); one JSON line per check
 *
 * Protocol (vk_dmabuf_xproc.c): the exporter sends 16 bytes (uint64 row pitches of image 0 and 1) with three descriptors (a 64 KiB buffer, image 0 = 64x64 R8G8B8A8, image 1 =
 * 32x48 B8G8R8A8), each image row holding pat(3 + k, row * width * 4 + x); we answer 'C' when done and wait for the exporter to close.  Checks: the EGLImage import succeeds,
 * a GL draw samples it, and the read-back equals the exporter's bytes (so the GPU-rendered Venus image is visible to a GL consumer through the dma-buf).
 */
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
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define DRM_ABGR8888 0x34324241u   /* VK_FORMAT_R8G8B8A8_UNORM bytes R,G,B,A */
#define DRM_ARGB8888 0x34325241u   /* VK_FORMAT_B8G8R8A8_UNORM bytes B,G,R,A */
static const uint32_t IMG_W[2] = { 64, 32 }, IMG_H[2] = { 64, 48 }, IMG_FORMAT[2] = { DRM_ABGR8888, DRM_ARGB8888 };

static int failures;
static void check(const char *name, bool ok, const char *detail)
{
    printf("{\"check\":\"%s\",\"ok\":%s,\"detail\":\"%s\"}\n", name, ok ? "true" : "false", detail ? detail : "");
    fflush(stdout);
    if (!ok)
        failures++;
}
#define CHECKF(name, ok, ...) do { char _d[300]; snprintf(_d, sizeof(_d), __VA_ARGS__); check(name, ok, _d); } while (0)

static uint8_t pat(int which, uint32_t i) { return (uint8_t)(which * 91u + i * 7u + (i >> 8) * 13u + 1u); }

static GLuint compile(GLenum type, const char *source)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    return shader;
}

int main(int argc, char **argv)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    int l, c, fds[3], n = 0, k, node;
    uint64_t pitch[2];
    char control[CMSG_SPACE(sizeof(int) * 8)];
    struct iovec iov = { pitch, sizeof(pitch) };
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    struct cmsghdr *cm;
    const char *path = argc > 1 ? argv[1] : "/tmp/egl-peer.sock", *nodepath = argc > 2 ? argv[2] : "/dev/dri/card0";
    const int image0_pattern = argc > 3 ? atoi(argv[3]) : 3;       /* 6: the exporter wrote image 0 with a GPU copy (VK_XPROC_GPUFILL) */

    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    unlink(path);
    l = socket(AF_UNIX, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&sa, sizeof(sa)) || listen(l, 1)) {
        perror("listen");
        return 2;
    }
    printf("{\"event\":\"listening\"}\n");
    fflush(stdout);
    c = accept(l, NULL, NULL);
    if (recvmsg(c, &mh, 0) != (ssize_t)sizeof(pitch)) {
        check("peer_receive", false, "pitches did not arrive");
        return 1;
    }
    for (cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm))
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            int cnt = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int)), j;

            for (j = 0; j < cnt && n < 3; j++)
                memcpy(&fds[n++], CMSG_DATA(cm) + j * sizeof(int), sizeof(int));
        }
    CHECKF("peer_received_three_descriptors", n == 3, "%d descriptors, pitches %llu %llu", n, (unsigned long long)pitch[0], (unsigned long long)pitch[1]);
    if (n != 3)
        return 1;

    node = open(nodepath, O_RDWR | O_CLOEXEC);
    struct gbm_device *gbm = node >= 0 ? gbm_create_device(node) : NULL;
    CHECKF("gbm_device", gbm != NULL, "%s", nodepath);
    if (!gbm)
        return 1;
    EGLDisplay dpy = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL);
    EGLint major = 0, minor = 0;
    CHECKF("egl_init", dpy != EGL_NO_DISPLAY && eglInitialize(dpy, &major, &minor), "egl %d.%d", major, minor);
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attr);
    bool current = ctx != EGL_NO_CONTEXT && eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
    const char *renderer = current ? (const char *)glGetString(GL_RENDERER) : NULL;
    CHECKF("egl_context", current && renderer, "%s", renderer ? renderer : "no context");
    if (!current)
        return 1;
    PFNEGLCREATEIMAGEKHRPROC create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    GLuint vs = compile(GL_VERTEX_SHADER, "attribute vec2 p; varying vec2 uv; void main(){ uv = p * 0.5 + 0.5; gl_Position = vec4(p, 0.0, 1.0); }");
    GLuint fs = compile(GL_FRAGMENT_SHADER, "precision highp float; varying vec2 uv; uniform sampler2D t; void main(){ gl_FragColor = texture2D(t, uv); }");
    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glBindAttribLocation(program, 0, "p");
    glLinkProgram(program);
    glUseProgram(program);
    static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);

    EGLImageKHR kept[2] = { EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR };

    for (k = 0; k < 2; k++) {
        char name[48];
        uint32_t w = IMG_W[k], h = IMG_H[k], rb = w * 4, bad = 0, x, y;
        const EGLint attr[] = { EGL_WIDTH, (EGLint)w, EGL_HEIGHT, (EGLint)h, EGL_LINUX_DRM_FOURCC_EXT, (EGLint)IMG_FORMAT[k],
                                EGL_DMA_BUF_PLANE0_FD_EXT, fds[1 + k], EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0, EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)pitch[k], EGL_NONE };
        EGLImageKHR image = create_image(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attr);

        snprintf(name, sizeof(name), "import_image%d", k);
        CHECKF(name, image != EGL_NO_IMAGE_KHR, "egl error 0x%x", eglGetError());
        if (image == EGL_NO_IMAGE_KHR)
            continue;
        kept[k] = image;
        GLuint tex, rbo, fbo;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        target(GL_TEXTURE_2D, image);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glGenRenderbuffers(1, &rbo);
        glBindRenderbuffer(GL_RENDERBUFFER, rbo);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8_OES, w, h);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo);
        glViewport(0, 0, w, h);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glFinish();
        uint8_t *out = malloc((size_t)rb * h);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out);
        /* the exporter's memory bytes in image order are R,G,B,A (k=0) or B,G,R,A (k=1); GL returns R,G,B,A of what it sampled: compare channel-wise  */
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                const uint8_t *src = out + (size_t)y * rb + x * 4;     /* FBO row j samples texture row j: row 0 of the read-back is memory row 0 */
                uint8_t e[4];
                int ch;

                for (ch = 0; ch < 4; ch++)
                    e[ch] = pat(k == 0 ? image0_pattern : 3 + k, y * rb + x * 4 + ch);
                if (k == 1) {                  /* B,G,R,A bytes in memory: GL's (r,g,b,a) = (e2,e1,e0,e3) */
                    uint8_t t0 = e[0];

                    e[0] = e[2];
                    e[2] = t0;
                }
                for (ch = 0; ch < 3; ch++)
                    bad += src[ch] != e[ch];
            }
        snprintf(name, sizeof(name), "sample_image%d_equals_exporter", k);
        CHECKF(name, bad == 0, "%u of %u color bytes differ (GL_RENDERER %s)", bad, w * h * 3, renderer);
        free(out);
    }
    /* the other direction: what this GL consumer draws into the imported image is what the Vulkan exporter's own mapping reads (pat(5) rows over image 0, pat(2) over the second half
     * of the buffer, written through the descriptor's mapping like the stock child of vk_dmabuf_xproc) */
    if (kept[0] != EGL_NO_IMAGE_KHR) {
        uint32_t w = IMG_W[0], h = IMG_H[0], rb = w * 4, i;
        uint8_t *data = malloc((size_t)rb * h);
        GLuint src, dst, fbo;
        uint8_t *buf = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);

        for (i = 0; i < rb * h; i++)
            data[i] = pat(5, i);
        glActiveTexture(GL_TEXTURE0);
        glGenTextures(1, &src);
        glBindTexture(GL_TEXTURE_2D, src);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glGenTextures(1, &dst);
        glBindTexture(GL_TEXTURE_2D, dst);
        target(GL_TEXTURE_2D, kept[0]);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst, 0);
        CHECKF("draw_target_complete", glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "gl error 0x%x", glGetError());
        glBindTexture(GL_TEXTURE_2D, src);
        glViewport(0, 0, w, h);
        glDisable(GL_BLEND);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glFinish();
        if (buf != MAP_FAILED)
            for (i = 65536 / 2; i < 65536; i++)
                buf[i] = pat(2, i);
        check("wrote_importer_pattern", buf != MAP_FAILED, "image 0 drawn through GL, buffer second half stored");
        free(data);
    }
    if (write(c, "C", 1) != 1)
        failures++;
    {
        char ch;

        if (read(c, &ch, 1) < 0)
            ch = 0;
    }
    printf("{\"ok\":%s,\"renderer\":\"%s\"}\n", failures ? "false" : "true", renderer);
    return failures ? 1 : 0;
}
