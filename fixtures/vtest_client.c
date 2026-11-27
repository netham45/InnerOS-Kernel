/*
 * vtest_client.c - the NATIVE control of the virtio-gpu gates: a tiny vtest-4 client that speaks the protocol the way the core's FreeBSD-side client does (core/dev/
 * dev_gpu_vtest.c: CREATE_RENDERER, PROTOCOL_VERSION(4), GET_CAPSET(4,0), GET_PARAM, CONTEXT_INIT, SUBMIT_CMD2 with FLAG_RING_IDX, SYNC_WAIT + doorbell, blobs with
 * a descriptor message) against fixtures/vtest_peer.c.  Everything gpu_probe.c does through the Linux DRM driver is done here directly, so a difference between
 * the native run and the guest run is a difference in the path in between.  Portable POSIX (FreeBSD 11.0/11.4/14.4, Linux): cc -O2 -o vtest_client vtest_client.c
 *
 *   vtest_client SOCKET MODE [args]       one JSON line {"fixture":"vtest_client","mode":...,...,"ok":true|false,"failed":[...]}; exit status 0 iff ok
 *     caps [--expect-hex HEX | --expect-builtin]    handshake (+PING), GET_PARAM x2, GET_CAPSET; prints capset hex + fnv; the expectation compares it byte for byte
 *     handshake [MS]                  connect + handshake with a MS (default 2000) receive timeout: result and elapsed time (a stopped server -> "timeout")
 *     ctx N                           N x (connect, handshake, capset, params, CONTEXT_INIT, one round trip, close)
 *     maxctx MAX                      MAX+2 live contexts at once against `vtest_peer --max-ctx MAX`: the first MAX work, the next is closed at CONTEXT_INIT
 *     sync                            SYNC_CREATE/WRITE/READ/WAIT/UNREF semantics incl. a wait that is already satisfied
 *     blob SIZE COUNT                 COUNT blobs of SIZE bytes: create, descriptor, mmap, pattern A, write B, BLOBCHECK submit + wait, pattern C, unref
 *     fence RINGS N                   N fenced submits on each of RINGS rings, a SYNC_WAIT per fence: completion order per ring, final sync values
 *     script                          HOLD / RELEASE / DELAY scripts of the peer's fence engine
 *     lost KIND PID                   KIND = idle | fence | blob | inflight: set it up, SIGKILL PID (inflight: the peer kills itself on the submit), then observe EOF on
 *                                     the socket, EOF on the doorbell, the stale mapping, and the refused reconnect
 *     selftest                        caps + ctx 5 + sync + blob 4096x3 + blob 1 MiB x1 + fence 3 8 + script, one summary line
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
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "gpu_proto.h"

typedef uint32_t u32;
typedef uint64_t u64;
typedef uint8_t u8;

#define VCMD_RESOURCE_UNREF 3u
#define VCMD_CREATE_RENDERER 8u
#define VCMD_PING_PROTOCOL_VERSION 10u
#define VCMD_PROTOCOL_VERSION 11u
#define VCMD_GET_PARAM 15u
#define VCMD_GET_CAPSET 16u
#define VCMD_CONTEXT_INIT 17u
#define VCMD_RESOURCE_CREATE_BLOB 18u
#define VCMD_SYNC_CREATE 19u
#define VCMD_SYNC_UNREF 20u
#define VCMD_SYNC_READ 21u
#define VCMD_SYNC_WRITE 22u
#define VCMD_SYNC_WAIT 23u
#define VCMD_SUBMIT_CMD2 24u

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

static const char *pfx = "";                 /* key prefix: selftest runs several modes into one line */
#define JI(k, v) jraw(",\"%s%s\":%lld", pfx, (k), (long long)(v))
#define JS(k, v) jraw(",\"%s%s\":\"%s\"", pfx, (k), (v))

static void chk(int cond, const char *name)
{
    if (cond)
        return;
    nfailed++;
    snprintf(failed + strlen(failed), sizeof(failed) - strlen(failed), "%s\"%s%s\"", failed[0] ? "," : "", pfx, name);
}

static u64 now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000u + (u64)ts.tv_nsec / 1000000u;
}

/* ---- the connection ------------------------------------------------------------------------------------------------------------------------------- */

struct vc {
    int fd;
    int pending_fd;          /* a descriptor that arrived early (with the data before the descriptor message) */
};

static const char *sock_path;
static int rcv_timeout_ms = 5000;

static int vc_connect(struct vc *v)
{
    struct sockaddr_un un;
    struct timeval tv;

    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(un.sun_path))
        return -ENAMETOOLONG;
    strcpy(un.sun_path, sock_path);
    v->fd = socket(AF_UNIX, SOCK_STREAM, 0);
    v->pending_fd = -1;
    if (v->fd < 0)
        return -errno;
    tv.tv_sec = rcv_timeout_ms / 1000;
    tv.tv_usec = (rcv_timeout_ms % 1000) * 1000;
    setsockopt(v->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(v->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(v->fd, (struct sockaddr *)&un, sizeof(un)) != 0) {
        int e = errno;

        close(v->fd);
        v->fd = -1;
        return -e;
    }
    return 0;
}

static void vc_close(struct vc *v)
{
    if (v->fd >= 0)
        close(v->fd);
    if (v->pending_fd >= 0)
        close(v->pending_fd);
    v->fd = v->pending_fd = -1;
}

static int vc_send(struct vc *v, const void *b, size_t n)
{
    const char *p = b;

    while (n) {
        ssize_t r = send(v->fd, p, n, MSG_NOSIGNAL);

        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -(errno ? errno : EPIPE);
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

/* Receive exactly n bytes; collects descriptors that come along.  0, -EPIPE on EOF, -ETIMEDOUT on the receive timeout, or -errno. */
static int vc_recv(struct vc *v, void *b, size_t n)
{
    char *p = b;

    while (n) {
        char control[CMSG_SPACE(sizeof(int) * 4)];
        struct iovec iov = { p, n };
        struct msghdr msg;
        struct cmsghdr *cm;
        ssize_t r;

        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
        r = recvmsg(v->fd, &msg, 0);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0)
            return (errno == EAGAIN || errno == EWOULDBLOCK) ? -ETIMEDOUT : -errno;
        if (r == 0)
            return -EPIPE;
        for (cm = CMSG_FIRSTHDR(&msg); cm != NULL; cm = CMSG_NXTHDR(&msg, cm))
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                int k, cnt = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));

                for (k = 0; k < cnt; k++) {
                    int fd;

                    memcpy(&fd, (char *)CMSG_DATA(cm) + k * sizeof(int), sizeof(int));
                    if (v->pending_fd < 0)
                        v->pending_fd = fd;
                    else
                        close(fd);
                }
            }
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static int vc_cmd(struct vc *v, u32 id, const u32 *w, u32 words)
{
    u32 buf[2 + 16];

    if (words > 16)
        return -EINVAL;
    buf[0] = words;
    buf[1] = id;
    if (words)
        memcpy(&buf[2], w, words * 4u);
    return vc_send(v, buf, (2u + words) * 4u);
}

static int vc_reply(struct vc *v, u32 id, u32 max_words, u32 *words)
{
    u32 h[2];
    int e = vc_recv(v, h, sizeof(h));

    if (e)
        return e;
    if (h[1] != id || h[0] > max_words)
        return -EPROTO;
    *words = h[0];
    return 0;
}

/* The descriptor message: one data byte carrying the descriptor. */
static int vc_take_fd(struct vc *v, int *fd)
{
    u8 b;
    int e = vc_recv(v, &b, 1);

    if (e)
        return e;
    if (v->pending_fd < 0)
        return -EPROTO;
    *fd = v->pending_fd;
    v->pending_fd = -1;
    return 0;
}

static int vc_handshake(struct vc *v, int ping)
{
    static const char name[8] = "vtclnt";
    u8 msg[8 + sizeof(name)];
    u32 ver = 4, words, got;
    int e;

    ((u32 *)(void *)msg)[0] = (u32)sizeof(name);
    ((u32 *)(void *)msg)[1] = VCMD_CREATE_RENDERER;
    memcpy(msg + 8, name, sizeof(name));
    e = vc_send(v, msg, sizeof(msg));
    if (!e && ping) {
        e = vc_cmd(v, VCMD_PING_PROTOCOL_VERSION, NULL, 0);
        if (!e)
            e = vc_reply(v, VCMD_PING_PROTOCOL_VERSION, 0, &words);
    }
    if (!e)
        e = vc_cmd(v, VCMD_PROTOCOL_VERSION, &ver, 1);
    if (!e)
        e = vc_reply(v, VCMD_PROTOCOL_VERSION, 1, &words);
    if (!e && words != 1)
        e = -EPROTO;
    if (!e)
        e = vc_recv(v, &got, 4);
    if (!e && got != 4)
        e = -EPROTO;
    return e;
}

static u8 capset[4096];
static u32 capset_len;

static int vc_capset(struct vc *v)
{
    u32 req[2] = { GP_CAPSET_ID, 0 }, words, valid;
    int e = vc_cmd(v, VCMD_GET_CAPSET, req, 2);

    if (!e)
        e = vc_reply(v, VCMD_GET_CAPSET, 1 + 4096 / 4, &words);
    if (!e && words < 1)
        e = -EPROTO;
    if (!e)
        e = vc_recv(v, &valid, 4);
    if (e)
        return e;
    if (!valid || words == 1)
        return -ENOENT;
    e = vc_recv(v, capset, (words - 1) * 4u);
    if (!e)
        capset_len = (words - 1) * 4u;
    return e;
}

static int vc_param(struct vc *v, u32 param, u32 *valid, u32 *value)
{
    u32 words, r[2];
    int e = vc_cmd(v, VCMD_GET_PARAM, &param, 1);

    if (!e)
        e = vc_reply(v, VCMD_GET_PARAM, 2, &words);
    if (!e && words != 2)
        e = -EPROTO;
    if (!e)
        e = vc_recv(v, r, sizeof(r));
    if (!e) {
        *valid = r[0];
        *value = r[1];
    }
    return e;
}

static int vc_ctx_init(struct vc *v)
{
    u32 id = GP_CAPSET_ID;

    return vc_cmd(v, VCMD_CONTEXT_INIT, &id, 1);
}

/* Everything the core does for a new context. */
static int vc_open_context(struct vc *v)
{
    u32 valid, value;
    int e = vc_connect(v);

    if (!e)
        e = vc_handshake(v, 0);
    if (!e)
        e = vc_capset(v);
    if (!e)
        e = vc_param(v, 1, &valid, &value);
    if (!e)
        e = vc_ctx_init(v);
    if (e)
        vc_close(v);
    return e;
}

static int vc_sync_create(struct vc *v, u32 *id)
{
    u32 init[2] = { 0, 0 }, words, r;
    int e = vc_cmd(v, VCMD_SYNC_CREATE, init, 2);

    if (!e)
        e = vc_reply(v, VCMD_SYNC_CREATE, 1, &words);
    if (!e && words != 1)
        e = -EPROTO;
    if (!e)
        e = vc_recv(v, &r, 4);
    if (!e)
        *id = r;
    return e;
}

static int vc_sync_wait(struct vc *v, u32 id, u64 value, int *bell)
{
    u32 req[5] = { 0, 0xffffffffu, id, (u32)value, (u32)(value >> 32) }, words;
    int e = vc_cmd(v, VCMD_SYNC_WAIT, req, 5);

    if (!e)
        e = vc_reply(v, VCMD_SYNC_WAIT, 0, &words);
    if (!e)
        e = vc_take_fd(v, bell);
    return e;
}

static int vc_sync_read(struct vc *v, u32 id, u64 *value)
{
    u32 words, r[2];
    int e = vc_cmd(v, VCMD_SYNC_READ, &id, 1);

    if (!e)
        e = vc_reply(v, VCMD_SYNC_READ, 2, &words);
    if (!e && words != 2)
        e = -EPROTO;
    if (!e)
        e = vc_recv(v, r, sizeof(r));
    if (!e)
        *value = r[0] | ((u64)r[1] << 32);
    return e;
}

static int vc_sync_write(struct vc *v, u32 id, u64 value)
{
    u32 w[3] = { id, (u32)value, (u32)(value >> 32) };

    return vc_cmd(v, VCMD_SYNC_WRITE, w, 3);
}

/* One batch, FLAG_RING_IDX, `cmd_dw` command dwords, an optional (sync, value) point.  Layout exactly as the core builds it. */
static int vc_submit(struct vc *v, u32 ring, const u32 *cmd, u32 cmd_dw, u32 sync, u64 value)
{
    u32 nsync = sync ? 1u : 0u, total = 1u + 8u + cmd_dw + 3u * nsync;
    u32 *m = calloc(total + 2u, 4);
    int e;

    if (m == NULL)
        return -ENOMEM;
    m[0] = total;
    m[1] = VCMD_SUBMIT_CMD2;
    m[2] = 1;
    m[3] = 1;                       /* FLAG_RING_IDX */
    m[4] = 1 + 8;                   /* cmd_offset */
    m[5] = cmd_dw;
    m[6] = 1 + 8 + cmd_dw;          /* sync_offset */
    m[7] = nsync;
    m[8] = ring;
    m[9] = 0;
    m[10] = 0;
    memcpy(&m[11], cmd, cmd_dw * 4u);
    if (nsync) {
        m[11 + cmd_dw] = sync;
        m[12 + cmd_dw] = (u32)value;
        m[13 + cmd_dw] = (u32)(value >> 32);
    }
    e = vc_send(v, m, (total + 2u) * 4u);
    free(m);
    return e;
}

static int vc_script(struct vc *v, u32 ring, u32 op, u64 a, u32 sync, u64 value)
{
    u32 cmd[4] = { GP_MAGIC, op, (u32)a, (u32)(a >> 32) };

    return vc_submit(v, ring, cmd, 4, sync, value);
}

static int vc_blob_create(struct vc *v, u64 size, u64 blob_id, u32 *res, int *fd)
{
    u32 req[6] = { 2, 3, (u32)size, (u32)(size >> 32), (u32)blob_id, (u32)(blob_id >> 32) }, words, r;
    int e = vc_cmd(v, VCMD_RESOURCE_CREATE_BLOB, req, 6);

    if (!e)
        e = vc_reply(v, VCMD_RESOURCE_CREATE_BLOB, 1, &words);
    if (!e && words != 1)
        e = -EPROTO;
    if (!e)
        e = vc_recv(v, &r, 4);
    if (!e && r == 0)
        e = -EPROTO;
    if (!e)
        e = vc_take_fd(v, fd);
    if (!e)
        *res = r;
    return e;
}

static int vc_unref(struct vc *v, u32 res)
{
    return vc_cmd(v, VCMD_RESOURCE_UNREF, &res, 1);
}

/* 1 = signalled (one byte), 0 = not yet, -1 = EOF without data (the server died), -2 = error.  Waits up to ms. */
static int bell_state(int fd, int ms)
{
    struct pollfd pf = { fd, POLLIN, 0 };
    int r = poll(&pf, 1, ms);
    char b;
    ssize_t n;

    if (r < 0)
        return -2;
    if (r == 0)
        return 0;
    n = read(fd, &b, 1);
    if (n == 1)
        return 1;
    if (n == 0)
        return -1;
    return -2;
}

/* Readable without consuming. */
static int bell_peek(int fd)
{
    struct pollfd pf = { fd, POLLIN, 0 };

    return poll(&pf, 1, 0) > 0;
}

/* ---- modes ---------------------------------------------------------------------------------------------------------------------------------------- */

static void to_hex(char *out, const u8 *b, u32 n)
{
    u32 i;

    for (i = 0; i < n; i++)
        sprintf(out + 2 * i, "%02x", b[i]);
}

static void mode_caps(int argc, char **argv)
{
    struct vc v;
    u32 valid = 0, value = 0, valid2 = 0, value2 = 0;
    int e = vc_connect(&v), builtin = 0, a;
    const char *expect = NULL;
    static char hex[8200];

    for (a = 0; a < argc; a++) {
        if (!strcmp(argv[a], "--expect-builtin"))
            builtin = 1;
        else if (a + 1 < argc && !strcmp(argv[a], "--expect-hex"))
            expect = argv[++a];
    }
    chk(e == 0, "connect");
    if (!e)
        e = vc_handshake(&v, 1);
    chk(e == 0, "handshake");
    if (!e)
        e = vc_capset(&v);
    chk(e == 0, "capset");
    if (!e)
        e = vc_param(&v, 1, &valid, &value);
    chk(e == 0 && valid == 1, "param-timelines");
    if (!e)
        e = vc_param(&v, 2, &valid2, &value2);
    chk(e == 0, "param-syncobj");
    JI("errno", -e);
    JI("capset_bytes", capset_len);
    to_hex(hex, capset, capset_len);
    jraw(",\"%scapset_hex\":\"%s\"", pfx, hex);
    jraw(",\"%scapset_fnv\":\"%016llx\"", pfx, (unsigned long long)gp_fnv(capset, capset_len));
    JI("max_timelines", value);
    JI("has_syncobj_valid", valid2);
    if (builtin) {
        u32 i, bad = 0;

        for (i = 0; i < capset_len; i++)
            bad += capset[i] != gp_capset_byte(i);
        chk(capset_len == GP_CAPSET_BUILTIN_LEN && bad == 0, "capset-builtin");
    }
    if (expect != NULL) {
        u32 i, n = (u32)strlen(expect);

        chk(n == capset_len * 2 && strncasecmp(expect, hex, n) == 0, "capset-expected");
        (void)i;
    }
    vc_close(&v);
}

static void mode_handshake(int argc, char **argv)
{
    struct vc v;
    u64 t0 = now_ms();
    int e;

    if (argc > 0)
        rcv_timeout_ms = atoi(argv[0]);
    e = vc_connect(&v);
    if (!e)
        e = vc_handshake(&v, 0);
    JI("errno", -e);
    JS("result", e == 0 ? "ok" : e == -ETIMEDOUT ? "timeout" : e == -ECONNREFUSED ? "refused" : e == -ENOENT ? "absent" : e == -EPIPE ? "eof" : "error");
    JI("elapsed_ms", now_ms() - t0);
    chk(e == 0, "handshake");
    vc_close(&v);
}

static void mode_ctx(int argc, char **argv)
{
    int n = argc > 0 ? atoi(argv[0]) : 5, i, bad = 0;
    u64 t0 = now_ms();

    for (i = 0; i < n; i++) {
        struct vc v;
        u32 sid = 0;
        int e = vc_open_context(&v);

        if (!e)
            e = vc_sync_create(&v, &sid);
        if (e || sid == 0)
            bad++;
        vc_close(&v);
    }
    JI("contexts", n);
    JI("failed_contexts", bad);
    JI("elapsed_ms", now_ms() - t0);
    chk(bad == 0, "contexts");
}

static void mode_maxctx(int argc, char **argv)
{
    int max = argc > 0 ? atoi(argv[0]) : 4, i, good = 0, refused = 0;
    struct vc *v = calloc((size_t)max + 2u, sizeof(*v));

    for (i = 0; i < max + 2; i++) {
        u32 sid = 0;
        int e = vc_open_context(&v[i]);

        if (!e)
            e = vc_sync_create(&v[i], &sid);            /* a closed connection shows up as a failed round trip */
        if (e == 0 && sid)
            good++;
        else
            refused++;
    }
    for (i = 0; i < max + 2; i++)
        if (v[i].fd >= 0)
            vc_close(&v[i]);
    JI("good", good);
    JI("refused", refused);
    chk(good == max && refused == 2, "max-ctx");
}

static void mode_sync(void)
{
    struct vc v;
    u32 s1 = 0, s2 = 0;
    u64 val = 0;
    int e = vc_open_context(&v), bell = -1, st;

    chk(e == 0, "context");
    if (e)
        return;
    chk(vc_sync_create(&v, &s1) == 0 && s1 != 0, "create-1");
    chk(vc_sync_create(&v, &s2) == 0 && s2 != 0 && s2 != s1, "create-2");
    chk(vc_sync_read(&v, s1, &val) == 0 && val == 0, "read-initial");
    chk(vc_sync_wait(&v, s1, 5, &bell) == 0 && bell >= 0, "wait-create");
    st = bell_state(bell, 100);
    chk(st == 0, "wait-not-ready");
    chk(vc_sync_write(&v, s1, 4) == 0, "write-4");
    chk(vc_sync_read(&v, s1, &val) == 0 && val == 4, "read-4");
    st = bell_state(bell, 100);
    chk(st == 0, "wait-still-not-ready");
    chk(vc_sync_write(&v, s1, 7) == 0, "write-7");
    st = bell_state(bell, 2000);
    chk(st == 1, "wait-signalled");
    close(bell);
    bell = -1;
    chk(vc_sync_wait(&v, s1, 6, &bell) == 0 && bell >= 0, "wait-satisfied-create");
    chk(bell_state(bell, 2000) == 1, "wait-satisfied-at-once");
    close(bell);
    chk(vc_sync_write(&v, s1, 3) == 0 && vc_sync_read(&v, s1, &val) == 0 && val == 7, "value-never-decreases");
    chk(vc_cmd(&v, VCMD_SYNC_UNREF, &s2, 1) == 0, "unref");
    chk(vc_sync_read(&v, s1, &val) == 0, "still-alive");
    vc_close(&v);
}

static sigjmp_buf jb;
static volatile sig_atomic_t guarded;
static void on_bus(int s)
{
    (void)s;
    if (guarded)
        siglongjmp(jb, 1);
    _exit(99);
}

static void mode_blob(int argc, char **argv)
{
    u64 size = argc > 0 ? strtoull(argv[0], NULL, 0) : 4096;
    int count = argc > 1 ? atoi(argv[1]) : 1, i, a_ok = 0, c_ok = 0, created = 0;
    struct vc v;
    u32 sid = 0;
    u64 t0 = now_ms(), seq = 0;
    int e = vc_open_context(&v);

    chk(e == 0, "context");
    if (e)
        return;
    chk(vc_sync_create(&v, &sid) == 0 && sid != 0, "sync");
    for (i = 0; i < count; i++) {
        u32 res = 0;
        int fd = -1, bell = -1;
        struct stat st;
        u8 *m;
        u64 id = 1000u + (u64)i, first = 0;

        e = vc_blob_create(&v, size, id, &res, &fd);
        if (e) {
            chk(0, "blob-create");
            break;
        }
        created++;
        memset(&st, 0, sizeof(st));
        chk(fstat(fd, &st) == 0 && (u64)st.st_size >= size, "blob-fstat-size");
        m = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        chk(m != MAP_FAILED, "blob-mmap");
        if (m == MAP_FAILED) {
            close(fd);
            break;
        }
        if (gp_verify(m, size, GP_PAT_A, id, &first) == 0)
            a_ok++;
        else
            chk(0, "pattern-A-from-peer");
        gp_fill(m, size, GP_PAT_B, id);
        seq++;
        if (vc_script(&v, 0, GP_OP_BLOBCHECK, id, sid, seq) != 0)
            chk(0, "submit-blobcheck");
        if (vc_sync_wait(&v, sid, seq, &bell) != 0) {
            chk(0, "wait-blobcheck");
            munmap(m, (size_t)size);
            close(fd);
            break;
        }
        chk(bell_state(bell, 5000) == 1, "blobcheck-fence");
        close(bell);
        if (gp_verify(m, size, GP_PAT_C, id, &first) == 0)
            c_ok++;
        else
            chk(0, "pattern-C-from-peer");
        vc_unref(&v, res);
        munmap(m, (size_t)size);
        close(fd);
    }
    JI("size", size);
    JI("blobs", created);
    JI("pattern_a_ok", a_ok);
    JI("pattern_c_ok", c_ok);
    JI("elapsed_ms", now_ms() - t0);
    chk(created == count && a_ok == count && c_ok == count, "blobs");
    vc_close(&v);
}

static void mode_fence(int argc, char **argv)
{
    int rings = argc > 0 ? atoi(argv[0]) : 2, n = argc > 1 ? atoi(argv[1]) : 8, r, k, order_violations = 0, done = 0, total;
    struct vc v;
    u32 *sid;
    int *bell;
    int e = vc_open_context(&v);
    u64 dl;
    u64 t0 = now_ms();

    chk(e == 0, "context");
    if (e)
        return;
    sid = calloc((size_t)rings, sizeof(*sid));
    bell = calloc((size_t)rings * (size_t)n, sizeof(*bell));
    total = rings * n;
    for (r = 0; r < rings; r++)
        chk(vc_sync_create(&v, &sid[r]) == 0 && sid[r] != 0, "sync");
    for (k = 1; k <= n; k++)
        for (r = 0; r < rings; r++) {
            u32 cmd[4] = { 0xfeed0000u + (u32)r, (u32)k, 0, 0 };

            chk(vc_submit(&v, (u32)r, cmd, 4, sid[r], (u64)k) == 0, "submit");
        }
    for (r = 0; r < rings; r++)
        for (k = 1; k <= n; k++)
            chk(vc_sync_wait(&v, sid[r], (u64)k, &bell[r * n + k - 1]) == 0, "wait");
    dl = now_ms() + 20000;
    {
        char *sig = calloc((size_t)total, 1);

        while (done < total && now_ms() < dl) {
            struct pollfd *pf = calloc((size_t)total, sizeof(*pf));
            int i, pending = 0;

            for (i = 0; i < total; i++) {
                pf[i].fd = sig[i] ? -1 : bell[i];
                pf[i].events = POLLIN;
                pending += !sig[i];
            }
            if (pending)
                poll(pf, (nfds_t)total, 50);
            for (i = total - 1; i >= 0; i--)                    /* newest first: a later fence seen signalled must find every earlier one signalled (the peer writes doorbells oldest first) */
                if (!sig[i] && bell_state(bell[i], 0) != 0) {
                    sig[i] = 1;
                    done++;
                }
            for (r = 0; r < rings; r++)
                for (k = 1; k < n; k++)
                    if (sig[r * n + k] && !sig[r * n + k - 1] && !bell_peek(bell[r * n + k - 1]))
                        order_violations++;
            free(pf);
        }
        free(sig);
    }
    for (r = 0; r < rings; r++) {
        u64 val = 0;

        chk(vc_sync_read(&v, sid[r], &val) == 0 && val == (u64)n, "final-value");
    }
    for (r = 0; r < total; r++)
        close(bell[r]);
    JI("rings", rings);
    JI("per_ring", n);
    JI("completed", done);
    JI("order_violations", order_violations);
    JI("elapsed_ms", now_ms() - t0);
    chk(done == total && order_violations == 0, "fences-in-order");
    free(sid);
    free(bell);
    vc_close(&v);
}

static void mode_script(void)
{
    struct vc v;
    u32 s = 0;
    int bell = -1, e = vc_open_context(&v);
    u64 t0;

    chk(e == 0, "context");
    if (e)
        return;
    chk(vc_sync_create(&v, &s) == 0 && s != 0, "sync");
    chk(vc_script(&v, 0, GP_OP_HOLD, 0, s, 1) == 0, "submit-hold");
    chk(vc_sync_wait(&v, s, 1, &bell) == 0, "wait-1");
    chk(bell_state(bell, 200) == 0, "held-not-signalled");
    chk(vc_script(&v, 0, GP_OP_RELEASE, 0, 0, 0) == 0, "submit-release");
    chk(bell_state(bell, 3000) == 1, "released-signalled");
    close(bell);
    t0 = now_ms();
    chk(vc_script(&v, 0, GP_OP_DELAY, 400, s, 2) == 0, "submit-delay");
    chk(vc_sync_wait(&v, s, 2, &bell) == 0, "wait-2");
    chk(bell_state(bell, 150) == 0, "delay-not-early");
    chk(bell_state(bell, 3000) == 1, "delay-signalled");
    JI("delay_ms", now_ms() - t0);
    chk(now_ms() - t0 >= 350, "delay-honoured");
    close(bell);
    /* hold then the connection dies: the doorbell must end in EOF, not a byte */
    chk(vc_script(&v, 1, GP_OP_HOLD, 0, s, 3) == 0, "submit-hold-2");
    chk(vc_sync_wait(&v, s, 3, &bell) == 0, "wait-3");
    chk(bell_state(bell, 100) == 0, "held-2");
    vc_close(&v);
    chk(bell_state(bell, 2000) == -1, "doorbell-eof-after-connection-close");
    close(bell);
}

static void mode_lost(int argc, char **argv)
{
    const char *kind = argc > 0 ? argv[0] : "idle";
    pid_t pid = argc > 1 ? (pid_t)atol(argv[1]) : 0;
    int inflight = !strcmp(kind, "inflight");
    struct vc v;
    u32 sid = 0, res = 0;
    int bell = -1, fd = -1, e = vc_open_context(&v), eof = 0, send_err = 0, k;
    u8 *m = MAP_FAILED;
    const u64 size = 65536, bid = 77;
    u64 t0;
    struct sigaction sa;

    chk(e == 0, "context");
    if (e)
        return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_bus;
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    chk(vc_sync_create(&v, &sid) == 0 && sid, "sync");
    if (!strcmp(kind, "fence")) {
        chk(vc_script(&v, 0, GP_OP_HOLD, 0, sid, 1) == 0, "submit-hold");
        chk(vc_sync_wait(&v, sid, 1, &bell) == 0 && bell >= 0, "wait");
        chk(bell_state(bell, 100) == 0, "fence-outstanding");
    } else if (!strcmp(kind, "blob")) {
        chk(vc_blob_create(&v, size, bid, &res, &fd) == 0, "blob");
        m = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        chk(m != MAP_FAILED && gp_verify(m, size, GP_PAT_A, bid, NULL) == 0, "mapped-pattern-A");
    }
    t0 = now_ms();
    if (inflight)
        chk(vc_script(&v, 0, GP_OP_DIE_RECV, 0, sid, 1) == 0, "submit-die");
    else if (pid > 0)
        chk(kill(pid, SIGKILL) == 0, "kill");
    /* EOF on the socket (within 2 s) */
    {
        u8 b;
        u64 dl = now_ms() + 3000;

        for (;;) {
            struct pollfd pf = { v.fd, POLLIN, 0 };
            int r = poll(&pf, 1, 100);

            if (r > 0) {
                ssize_t n = recv(v.fd, &b, 1, 0);

                if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
                    eof = 1;
                    break;
                }
            }
            if (now_ms() > dl)
                break;
        }
    }
    JI("eof_ms", now_ms() - t0);
    chk(eof, "socket-eof");
    for (k = 0; k < 3; k++) {
        u32 w = sid;
        int se = vc_cmd(&v, VCMD_SYNC_UNREF, &w, 1);

        if (se) {
            send_err = -se;
            break;
        }
    }
    JI("send_errno", send_err);
    chk(send_err == EPIPE || send_err == ECONNRESET, "send-fails");
    if (bell >= 0) {
        int st = bell_state(bell, 2000);

        JI("doorbell", st);
        chk(st == -1, "doorbell-eof");
        close(bell);
    }
    if (m != MAP_FAILED) {
        volatile u64 bad = ~0ull;

        guarded = 1;
        if (sigsetjmp(jb, 1) == 0)
            bad = gp_verify(m, size, GP_PAT_A, bid, NULL);
        guarded = 0;
        JI("stale_mismatch", (long long)bad);
        chk(bad == 0, "mapping-stale-but-readable");
        chk(munmap(m, (size_t)size) == 0, "unmap");
    }
    if (fd >= 0)
        close(fd);
    vc_close(&v);
    {
        struct vc w;
        int ce = vc_connect(&w);

        JI("reconnect_errno", -ce);
        chk(ce == -ECONNREFUSED || ce == -ENOENT, "reconnect-refused");
        if (!ce)
            vc_close(&w);
    }
}

static void mode_selftest(void)
{
    char *a1[] = { "--expect-builtin" };
    char *a2[] = { "5" }, *a3[] = { "4096", "3" }, *a4[] = { "1048576", "1" }, *a5[] = { "3", "8" };

    pfx = "caps_";
    mode_caps(1, a1);
    pfx = "ctx_";
    mode_ctx(1, a2);
    pfx = "sync_";
    mode_sync();
    pfx = "blob_small_";
    mode_blob(2, a3);
    pfx = "blob_1m_";
    mode_blob(2, a4);
    pfx = "fence_";
    mode_fence(2, a5);
    pfx = "script_";
    mode_script();
}

int main(int argc, char **argv)
{
    const char *mode;
    int ok;

    if (argc < 3) {
        fprintf(stderr, "usage: vtest_client SOCKET {caps|handshake|ctx|maxctx|sync|blob|fence|script|lost|selftest} [args]\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    sock_path = argv[1];
    mode = argv[2];
    jraw("{\"fixture\":\"vtest_client\",\"mode\":\"%s\"", mode);
    if (!strcmp(mode, "caps"))
        mode_caps(argc - 3, argv + 3);
    else if (!strcmp(mode, "handshake"))
        mode_handshake(argc - 3, argv + 3);
    else if (!strcmp(mode, "ctx"))
        mode_ctx(argc - 3, argv + 3);
    else if (!strcmp(mode, "maxctx"))
        mode_maxctx(argc - 3, argv + 3);
    else if (!strcmp(mode, "sync"))
        mode_sync();
    else if (!strcmp(mode, "blob"))
        mode_blob(argc - 3, argv + 3);
    else if (!strcmp(mode, "fence"))
        mode_fence(argc - 3, argv + 3);
    else if (!strcmp(mode, "script"))
        mode_script();
    else if (!strcmp(mode, "lost"))
        mode_lost(argc - 3, argv + 3);
    else if (!strcmp(mode, "selftest"))
        mode_selftest();
    else {
        fprintf(stderr, "unknown mode %s\n", mode);
        return 2;
    }
    ok = nfailed == 0;
    jraw(",\"ok\":%s,\"failed\":[%s]}", ok ? "true" : "false", failed);
    puts(jbuf);
    return ok ? 0 : 1;
}
