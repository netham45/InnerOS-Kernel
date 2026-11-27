/*
 * bridge_dmabuf_peer.c - FreeBSD-side stand-in Wayland server for the dma-buf half of the socket bridge (S2, B16).  A Linux guest process exports Venus buffers and
 * images as dma-bufs (vk_dmabuf_xproc --send); the guest kernel translates each dma-buf of the host-3D blob to the FreeBSD shared-memory object behind it, and this process
 * proves it holds that very object: it maps what it received, checks the exporter's bytes, stores its own, and the exporter sees them.
 *
 *   bridge_dmabuf_peer DIR NAME
 *
 * One connection (the fixture's protocol, vk_dmabuf_xproc.c): the exporter sends 16 bytes (the row pitches of the two images, uint64 x 2) with THREE descriptors (a 64 KiB
 * buffer, a 64x64 RGBA8 image, a 32x48 BGRA8 image).  We check pat(1) over the first half of the buffer and pat(3 + k) over the image rows, write pat(2) over the second half of
 * the buffer and pat(5) over image 0 (rows `pitch` apart, 4*width bytes each), reply 'C', and wait for the exporter to close.  One JSON line per check, then
 * {"event":"served","rc":N}.  SIGTERM unlinks the socket and exits 0.  FreeBSD 11.x/14.x.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#define BUF_BYTES (64 * 1024)
static const uint32_t IMG_W[2] = { 64, 32 };
static const uint32_t IMG_H[2] = { 64, 48 };

static volatile sig_atomic_t stop;
static void on_term(int s) { (void)s; stop = 1; }

static uint8_t pat(int which, uint32_t i) { return (uint8_t)(which * 91u + i * 7u + (i >> 8) * 13u + 1u); }

static int failed;
static void row(const char *name, int ok, const char *detail)
{
    printf("{\"check\":\"%s\",\"ok\":%s,\"detail\":\"%s\"}\n", name, ok ? "true" : "false", detail);
    fflush(stdout);
    if (!ok)
        failed = 1;
}

static uint8_t *map_fd(int fd, size_t need, const char *name)
{
    struct stat st;
    char detail[128];
    void *p;

    if (fstat(fd, &st) != 0) {
        snprintf(detail, sizeof(detail), "fstat: %s", strerror(errno));
        row(name, 0, detail);
        return NULL;
    }
    snprintf(detail, sizeof(detail), "size %lld mode %o", (long long)st.st_size, (unsigned)st.st_mode);
    if ((size_t)st.st_size < need) {
        row(name, 0, detail);
        return NULL;
    }
    p = mmap(NULL, need, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        snprintf(detail, sizeof(detail), "mmap: %s", strerror(errno));
        row(name, 0, detail);
        return NULL;
    }
    return p;
}

static int serve(int s)
{
    char control[CMSG_SPACE(sizeof(int) * 8)];
    uint64_t pitch[2];
    struct iovec iov = { pitch, sizeof(pitch) };
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    struct cmsghdr *cm;
    int fds[3], n = 0, k;
    uint8_t *buf, *img[2];
    uint32_t i, r, x, bad;
    char detail[128];

    if (recvmsg(s, &mh, 0) != (ssize_t)sizeof(pitch)) {
        row("peer_receive", 0, "the pitches did not arrive");
        return 1;
    }
    for (cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm))
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            int cnt = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int)), j;

            for (j = 0; j < cnt; j++) {
                if (n < 3)
                    memcpy(&fds[n++], CMSG_DATA(cm) + j * sizeof(int), sizeof(int));
            }
        }
    snprintf(detail, sizeof(detail), "%d descriptors, pitches %llu %llu", n, (unsigned long long)pitch[0], (unsigned long long)pitch[1]);
    row("peer_received_three_descriptors", n == 3, detail);
    if (n != 3)
        return 1;
    buf = map_fd(fds[0], BUF_BYTES, "peer_map_buffer");
    img[0] = map_fd(fds[1], (size_t)pitch[0] * IMG_H[0], "peer_map_image0");
    img[1] = map_fd(fds[2], (size_t)pitch[1] * IMG_H[1], "peer_map_image1");
    if (!buf || !img[0] || !img[1])
        return 1;
    for (bad = 0, i = 0; i < BUF_BYTES / 2; i++)
        bad += buf[i] != pat(1, i);
    snprintf(detail, sizeof(detail), "%u of %u bytes differ", bad, BUF_BYTES / 2);
    row("peer_sees_exporters_buffer_bytes", bad == 0, detail);
    for (k = 0; k < 2; k++) {
        uint32_t rb = IMG_W[k] * 4u;
        char name[48];

        for (bad = 0, r = 0; r < IMG_H[k]; r++)
            for (x = 0; x < rb; x++)
                bad += img[k][(size_t)r * pitch[k] + x] != pat(3 + k, r * rb + x);
        snprintf(name, sizeof(name), "peer_sees_exporters_image%d_rows", k);
        snprintf(detail, sizeof(detail), "%u bytes differ", bad);
        row(name, bad == 0, detail);
    }
    for (i = BUF_BYTES / 2; i < BUF_BYTES; i++)
        buf[i] = pat(2, i);
    for (r = 0; r < IMG_H[0]; r++)
        for (x = 0; x < IMG_W[0] * 4u; x++)
            img[0][(size_t)r * pitch[0] + x] = pat(5, r * IMG_W[0] * 4u + x);
    msync(buf, BUF_BYTES, MS_ASYNC);
    if (write(s, "C", 1) != 1) {
        row("peer_reply", 0, "write");
        return 1;
    }
    row("peer_reply", 1, "C");
    {                                               /* the exporter closes when it has verified; until then our mappings stay */
        struct pollfd p = { s, POLLIN, 0 };
        char c;

        (void)poll(&p, 1, 60000);
        if (read(s, &c, 1) < 0)
            c = 0;
    }
    return failed;
}

int main(int argc, char **argv)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    int l, c, rc;

    if (argc != 3) {
        fprintf(stderr, "usage: bridge_dmabuf_peer DIR NAME\n");
        return 2;
    }
    signal(SIGTERM, on_term);
    signal(SIGPIPE, SIG_IGN);
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s/%s", argv[1], argv[2]);
    unlink(sa.sun_path);
    l = socket(AF_UNIX, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(l, 4) != 0) {
        perror("bind/listen");
        return 1;
    }
    chmod(sa.sun_path, 0666);
    while (!stop) {
        struct pollfd p = { l, POLLIN, 0 };

        if (poll(&p, 1, 200) <= 0)
            continue;
        c = accept(l, NULL, NULL);
        if (c < 0)
            continue;
        rc = serve(c);
        close(c);
        printf("{\"event\":\"served\",\"rc\":%d}\n", rc);
        fflush(stdout);
    }
    unlink(sa.sun_path);
    return 0;
}
