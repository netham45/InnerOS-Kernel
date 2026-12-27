/*
 * vtest_peer.c - a fake vtest-4 server for the virtio-gpu gates: no GPU, no virglrenderer.  Portable POSIX (FreeBSD 11.0/11.4/14.4 natively, Linux for the
 * workstation self-test); build with `cc -O2 -pthread -o vtest_peer vtest_peer.c`.
 *
 *   vtest_peer DIR NAME [options]        listens on the AF_UNIX stream socket DIR/NAME (any older file is unlinked first, like ps5wl)
 *   vtest_peer --print-capset [--capset-file F]    prints the capset the peer serves as hex and exits
 *
 * Protocol 4 (virglrenderer 1.2.0 vtest/vtest_protocol.h; replies as vtest_renderer.c sends them), one thread per connection:
 *   CREATE_RENDERER (bytes, no reply)   PING_PROTOCOL_VERSION   PROTOCOL_VERSION -> min(client, 4)   GET_PARAM(MAX_TIMELINE_COUNT, HAS_TIMELINE_SYNCOBJ)
 *   GET_CAPSET(4, 0) -> the capset (built-in 160 bytes or --capset-file)   CONTEXT_INIT(4) (no reply)
 *   RESOURCE_CREATE_BLOB(HOST3D; MAPPABLE/SHAREABLE/CROSS_DEVICE) -> [res id] + one descriptor message: a shared-memory object (SHM_ANON on FreeBSD, so DTYPE_SHM;
 *       memfd on Linux) of the requested size via SCM_RIGHTS; the peer keeps its own mapping (blob-check, fixtures/gpu_proto.h)
 *   RESOURCE_UNREF   SYNC_CREATE/UNREF/READ/WRITE   SYNC_WAIT -> reply (no data) + a pipe read end that carries one byte once the sync points reached their values
 *       (at once when they already have), then the write end is closed (--doorbell keep: it stays open until the connection ends, eventfd-like)
 *   SUBMIT_CMD2 (FLAG_RING_IDX batches, no syncobjs): the command bytes are recorded; the "fence engine" signals the batch's sync points per ring, in submit order
 *   Anything else, or a malformed command, closes the connection (logged as `violation`).
 * The process dying closes every descriptor: peers and doorbells see EOF.
 *
 * Fence engine rules: --delay-ms N (a submit signals N ms after it arrived), --lag N (and not before N further submits arrived on the connection); per submit the
 * script commands of gpu_proto.h (HOLD/DELAY/RELEASE/BLOBCHECK/DIE_RECV/DIE_EXEC) override them.
 *
 * Options: --delay-ms N  --lag N  --die-after N (kill -9 self when the Nth work command arrives: SUBMIT_CMD2, RESOURCE_CREATE_BLOB, SYNC_WAIT, SYNC_CREATE, RESOURCE_UNREF)
 *   --refuse-context[=accept|create|init] (close the connection at accept / CREATE_RENDERER / CONTEXT_INIT; default accept)  --capset-file F  --log FILE (JSON lines)
 *   --max-ctx N (connections past CONTEXT_INIT alive at once; the next one is closed at CONTEXT_INIT)  --timelines N (MAX_TIMELINE_COUNT, default 64, at most 64)
 *   --doorbell close|keep  --max-blob-mib N (default 1024)  --mode OCTAL (socket mode, default 0666)
 * SIGUSR1 logs a `stats` line; SIGTERM/SIGINT unlink the socket and exit.  stdout: one JSON line {"fixture":"vtest_peer","event":"listening",...}.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "gpu_proto.h"

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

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
#define VCMD_SET_LIMITS 0x120u                   /* guest memory (core/dev/dev_gpu.h): what the core asks before it takes a server; no pages are taken */
#define VCMD_POOL_SUBSCRIBE 0x126u
#define VCMD_CONTEXT_CLOSING 0x128u
#define VPARAM_GUEST_GPU 0x10A7u
#define MAX_RINGS 64u
#define MAX_CONN 512
#define MAX_PAYLOAD_BYTES (64u << 20)
#define MAX_WAIT_SYNCS 8u

static const char *cmd_name(u32 c)
{
    switch (c) {
    case VCMD_RESOURCE_UNREF: return "RESOURCE_UNREF";
    case VCMD_CREATE_RENDERER: return "CREATE_RENDERER";
    case VCMD_PING_PROTOCOL_VERSION: return "PING_PROTOCOL_VERSION";
    case VCMD_PROTOCOL_VERSION: return "PROTOCOL_VERSION";
    case VCMD_GET_PARAM: return "GET_PARAM";
    case VCMD_GET_CAPSET: return "GET_CAPSET";
    case VCMD_CONTEXT_INIT: return "CONTEXT_INIT";
    case VCMD_RESOURCE_CREATE_BLOB: return "RESOURCE_CREATE_BLOB";
    case VCMD_SYNC_CREATE: return "SYNC_CREATE";
    case VCMD_SYNC_UNREF: return "SYNC_UNREF";
    case VCMD_SYNC_READ: return "SYNC_READ";
    case VCMD_SYNC_WRITE: return "SYNC_WRITE";
    case VCMD_SYNC_WAIT: return "SYNC_WAIT";
    case VCMD_SUBMIT_CMD2: return "SUBMIT_CMD2";
    case VCMD_SET_LIMITS: return "SET_LIMITS";
    case VCMD_POOL_SUBSCRIBE: return "POOL_SUBSCRIBE";
    case VCMD_CONTEXT_CLOSING: return "CONTEXT_CLOSING";
    default: return "UNKNOWN";
    }
}

struct sub {                                     /* one batch of SUBMIT_CMD2 waiting for the fence engine */
    struct sub *next;
    u32 ring, nsync, op;
    u64 a;
    u32 *sp;                                     /* nsync (id, lo, hi) triples */
    int held;
    u32 lag;
    u64 due_ms;
};

struct wait {
    struct wait *next;
    int wfd, any;
    u32 n, id[MAX_WAIT_SYNCS];
    u64 val[MAX_WAIT_SYNCS];
};

struct blob {
    u32 res, flags;
    u64 blob_id, size;
    u8 *map;
};

struct conn {
    int fd, id, alive, created, ctx_inited, protocol;
    u32 nsync_cap, nblob_cap, next_res;
    u64 *syncv;
    u8 *synclive;
    struct blob **blobs;
    struct sub *rh[MAX_RINGS], *rt[MAX_RINGS];
    struct wait *waits, *parked;
    u32 npending;
};

static struct {
    pthread_mutex_t mu, logmu;
    pthread_cond_t cv;
    struct conn *conns[MAX_CONN];
    int lfd, nconns_total, quit;
    FILE *log;
    char path[256];
    u64 start_ms;
    u8 capset[4096];
    u32 capset_len;
    u32 delay_ms, lag, timelines, max_ctx, doorbell_keep, max_blob_mib;
    int refuse; /* 0 none, 1 accept, 2 create, 3 init */
    u64 die_after, work_cmds;
    u64 cmds, submits, blobs_created, blobs_live, blob_bytes_live, signals, conns_live, ctx_live, violations;
} G = { .mu = PTHREAD_MUTEX_INITIALIZER, .logmu = PTHREAD_MUTEX_INITIALIZER, .lfd = -1, .timelines = 64, .max_blob_mib = 1024, .doorbell_keep = 0 };

static u64 now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000u + (u64)ts.tv_nsec / 1000000u;
}

/* One JSON line: {"t":ms,"conn":N,"ev":"EV"<extra>}.  `extra` is a ready-made ,"k":v list or NULL. */
static void lg(int conn, const char *ev, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void lg(int conn, const char *ev, const char *fmt, ...)
{
    char extra[1024];
    va_list ap;

    if (G.log == NULL)
        return;
    extra[0] = 0;
    if (fmt != NULL) {
        va_start(ap, fmt);
        vsnprintf(extra, sizeof(extra), fmt, ap);
        va_end(ap);
    }
    pthread_mutex_lock(&G.logmu);
    fprintf(G.log, "{\"t\":%llu,\"conn\":%d,\"ev\":\"%s\"%s}\n", (unsigned long long)(now_ms() - G.start_ms), conn, ev, extra);
    fflush(G.log);
    pthread_mutex_unlock(&G.logmu);
}

static int send_all(int fd, const void *b, size_t n)
{
    const char *p = b;

    while (n) {
        ssize_t r = send(fd, p, n, MSG_NOSIGNAL);

        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static int recv_all(int fd, void *b, size_t n)
{
    char *p = b;

    while (n) {
        ssize_t r = recv(fd, p, n, 0);

        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

/* The vtest "descriptor message": one data byte carrying the descriptor. */
static int send_fd(int sock, int fd)
{
    char byte = 0, control[CMSG_SPACE(sizeof(int))];
    struct iovec iov = { &byte, 1 };
    struct msghdr msg;
    struct cmsghdr *cm;

    memset(&msg, 0, sizeof(msg));
    memset(control, 0, sizeof(control));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &fd, sizeof(int));
    for (;;) {
        ssize_t r = sendmsg(sock, &msg, MSG_NOSIGNAL);

        if (r < 0 && errno == EINTR)
            continue;
        return r == 1 ? 0 : -1;
    }
}

static int reply(struct conn *c, u32 cmd, const u32 *data, u32 words)
{
    u32 h[2] = { words, cmd };

    if (send_all(c->fd, h, sizeof(h)) != 0)
        return -1;
    return words ? send_all(c->fd, data, words * 4u) : 0;
}

/* A shared-memory object: SHM_ANON on FreeBSD (DTYPE_SHM), a memfd on Linux. */
static int shm_create(u64 size)
{
    int fd;

#ifdef __FreeBSD__
    fd = shm_open(SHM_ANON, O_RDWR, 0600);
#elif defined(SYS_memfd_create)
    fd = (int)syscall(SYS_memfd_create, "vtest-blob", 1u /* MFD_CLOEXEC */);
#else
    fd = -1;
    errno = ENOSYS;
#endif
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* ---- connection state (G.mu held unless noted) ---------------------------------------------------------------------------------------------------- */

static int syncs_grow(struct conn *c, u32 id)
{
    if (id >= c->nsync_cap) {
        u32 cap = c->nsync_cap ? c->nsync_cap : 64;
        u64 *v;
        u8 *l;

        while (cap <= id)
            cap *= 2;
        v = realloc(c->syncv, cap * sizeof(*v));
        if (v == NULL)
            return -1;
        c->syncv = v;
        l = realloc(c->synclive, cap);
        if (l == NULL)
            return -1;
        memset(l + c->nsync_cap, 0, cap - c->nsync_cap);
        c->synclive = l;
        c->nsync_cap = cap;
    }
    return 0;
}

static int sync_valid(const struct conn *c, u32 id)
{
    return id >= 1 && id < c->nsync_cap && c->synclive[id];
}

static void check_waits(struct conn *c)
{
    struct wait **pp = &c->waits, *w;

    while ((w = *pp) != NULL) {
        u32 i, ok = 0;

        for (i = 0; i < w->n; i++) {
            int reached = !sync_valid(c, w->id[i]) || c->syncv[w->id[i]] >= w->val[i];

            ok += reached;
        }
        if (w->any ? ok > 0 : ok == w->n) {
            char one = 1;
            ssize_t r = write(w->wfd, &one, 1);

            (void)r;
            lg(c->id, "doorbell", ",\"sync\":%u,\"value\":%llu", w->id[0], (unsigned long long)w->val[0]);
            *pp = w->next;
            if (G.doorbell_keep) {                       /* the write end stays open until the connection ends (eventfd-like): park it */
                w->next = c->parked;
                c->parked = w;
                continue;
            }
            close(w->wfd);
            free(w);
            continue;
        }
        pp = &w->next;
    }
}

static void blob_free(struct blob *b)
{
    if (b == NULL)
        return;
    if (b->map != NULL)
        munmap(b->map, b->size);
    G.blobs_live--;
    G.blob_bytes_live -= b->size;
    free(b);
}

static struct blob *blob_by_id(struct conn *c, u64 blob_id)
{
    u32 i;

    for (i = 1; i < c->nblob_cap; i++)
        if (c->blobs[i] != NULL && c->blobs[i]->blob_id == blob_id)
            return c->blobs[i];
    return NULL;
}

/* Classify what the covered bytes of a blob currently hold: 'A'..'D', or 'M' (a mixture). */
static char blob_state(const struct blob *b)
{
    u32 k;

    for (k = 0; k < 4; k++)
        if (gp_verify(b->map, b->size, k, b->blob_id, NULL) == 0)
            return (char)('A' + k);
    return 'M';
}

static void die_now(struct conn *c, const char *why)
{
    lg(c->id, "die", ",\"why\":\"%s\"", why);
    kill(getpid(), SIGKILL);
    _exit(137);
}

/* Execute one submit at the head of its ring: its script op, then its sync points. */
static void sub_execute(struct conn *c, struct sub *s)
{
    u32 i;

    if (s->op == GP_OP_DIE_EXEC)
        die_now(c, "die-exec");
    if (s->op == GP_OP_BLOBCHECK) {
        struct blob *b = blob_by_id(c, s->a);
        u64 first = 0, bad;

        if (b == NULL) {
            lg(c->id, "blobcheck", ",\"blob_id\":%llu,\"found\":0", (unsigned long long)s->a);
        } else {
            bad = gp_verify(b->map, b->size, GP_PAT_B, b->blob_id, &first);
            gp_fill(b->map, b->size, bad == 0 ? GP_PAT_C : GP_PAT_D, b->blob_id);
            lg(c->id, "blobcheck", ",\"blob_id\":%llu,\"found\":1,\"size\":%llu,\"ok\":%d,\"mismatch\":%llu,\"first_bad\":%llu", (unsigned long long)b->blob_id,
               (unsigned long long)b->size, bad == 0, (unsigned long long)bad, (unsigned long long)first);
        }
    }
    for (i = 0; i < s->nsync; i++) {
        u32 id = s->sp[i * 3];
        u64 v = s->sp[i * 3 + 1] | ((u64)s->sp[i * 3 + 2] << 32);

        if (sync_valid(c, id) && v > c->syncv[id])
            c->syncv[id] = v;
        G.signals++;
        lg(c->id, "signal", ",\"ring\":%u,\"sync\":%u,\"value\":%llu", s->ring, id, (unsigned long long)v);
    }
    check_waits(c);
    c->npending--;
    free(s->sp);
    free(s);
}

static void *engine_main(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&G.mu);
    for (;;) {
        u64 now = now_ms(), next = 0;
        int i;
        u32 r;

        for (i = 0; i < MAX_CONN; i++) {
            struct conn *c = G.conns[i];

            if (c == NULL)
                continue;
            for (r = 0; r < MAX_RINGS; r++) {
                struct sub *s;

                while ((s = c->rh[r]) != NULL && !s->held && s->lag == 0) {
                    if (s->due_ms > now) {
                        if (next == 0 || s->due_ms < next)
                            next = s->due_ms;
                        break;
                    }
                    c->rh[r] = s->next;
                    if (c->rh[r] == NULL)
                        c->rt[r] = NULL;
                    sub_execute(c, s);
                }
            }
        }
        if (next == 0) {
            pthread_cond_wait(&G.cv, &G.mu);
        } else {
            struct timespec ts;
            u64 wait_ms = next - now;

            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_sec += (time_t)(wait_ms / 1000u);
            ts.tv_nsec += (long)(wait_ms % 1000u) * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&G.cv, &G.mu, &ts);
        }
    }
    return NULL;
}

static void conn_teardown(struct conn *c, const char *why)
{
    u32 i, r;

    pthread_mutex_lock(&G.mu);
    for (i = 0; i < MAX_CONN; i++)
        if (G.conns[i] == c)
            G.conns[i] = NULL;
    for (r = 0; r < MAX_RINGS; r++) {
        struct sub *s;

        while ((s = c->rh[r]) != NULL) {
            c->rh[r] = s->next;
            free(s->sp);
            free(s);
        }
    }
    while (c->waits != NULL || c->parked != NULL) {
        struct wait *w = c->waits != NULL ? c->waits : c->parked;

        if (c->waits != NULL)
            c->waits = w->next;
        else
            c->parked = w->next;
        close(w->wfd);
        free(w);
    }
    for (i = 1; i < c->nblob_cap; i++) {
        if (c->blobs[i] != NULL)                          /* the guest's UNREF can arrive after its context's connection closed: the blob is dropped with the connection */
            lg(c->id, "blob_drop", ",\"res\":%u,\"blob_id\":%llu,\"state\":\"%c\"", i, (unsigned long long)c->blobs[i]->blob_id, blob_state(c->blobs[i]));
        blob_free(c->blobs[i]);
    }
    G.conns_live--;
    if (c->ctx_inited)
        G.ctx_live--;
    pthread_mutex_unlock(&G.mu);
    lg(c->id, "conn_close", ",\"why\":\"%s\"", why);
    close(c->fd);
    free(c->syncv);
    free(c->synclive);
    free(c->blobs);
    free(c);
}

/* ---- the protocol state machine -------------------------------------------------------------------------------------------------------------------- */

#define FAIL(msg) do { why = (msg); goto out; } while (0)

static int is_work_cmd(u32 cmd)
{
    return cmd == VCMD_SUBMIT_CMD2 || cmd == VCMD_RESOURCE_CREATE_BLOB || cmd == VCMD_SYNC_WAIT || cmd == VCMD_SYNC_CREATE || cmd == VCMD_RESOURCE_UNREF;
}

static void *conn_main(void *arg)
{
    struct conn *c = arg;
    const char *why = "eof";

    if (G.refuse == 1)
        FAIL("refused-accept");
    for (;;) {
        u32 h[2], n, cmd, *p = NULL;
        size_t bytes;
        u32 r[8];
        int ok = 1;

        if (recv_all(c->fd, h, sizeof(h)) != 0)
            FAIL("eof");
        n = h[0];
        cmd = h[1];
        bytes = cmd == VCMD_CREATE_RENDERER ? n : (size_t)n * 4u;
        if (bytes > MAX_PAYLOAD_BYTES)
            FAIL("violation:payload-too-large");
        p = malloc(bytes + 8);
        if (p == NULL)
            FAIL("nomem");
        if (bytes && recv_all(c->fd, p, bytes) != 0) {
            free(p);
            FAIL("eof");
        }
        pthread_mutex_lock(&G.mu);
        G.cmds++;
        pthread_mutex_unlock(&G.mu);
        lg(c->id, "cmd", ",\"cmd\":%u,\"name\":\"%s\",\"len\":%u", cmd, cmd_name(cmd), n);
        if (is_work_cmd(cmd)) {
            u64 k;

            pthread_mutex_lock(&G.mu);
            k = ++G.work_cmds;
            pthread_mutex_unlock(&G.mu);
            if (G.die_after && k >= G.die_after)
                die_now(c, "die-after");
        }
        switch (cmd) {
        case VCMD_CREATE_RENDERER:
            ok = !c->created && n >= 1 && n <= 256 && ((char *)p)[n - 1] == 0;
            if (ok) {
                c->created = 1;
                lg(c->id, "renderer", ",\"name\":\"%.64s\"", (char *)p);
                if (G.refuse == 2) {
                    free(p);
                    FAIL("refused-create");
                }
            }
            break;
        case VCMD_PING_PROTOCOL_VERSION:
            ok = c->created && n == 0;
            if (ok)
                ok = reply(c, cmd, NULL, 0) == 0;
            break;
        case VCMD_PROTOCOL_VERSION:
            ok = c->created && n == 1;
            if (ok) {
                c->protocol = p[0] < 4 ? (p[0] == 1 ? 0 : (int)p[0]) : 4;
                r[0] = (u32)c->protocol;
                ok = reply(c, cmd, r, 1) == 0;
            }
            break;
        case VCMD_GET_PARAM:
            ok = c->protocol >= 3 && n == 1;
            if (ok) {
                r[0] = r[1] = 0;
                if (p[0] == 1) {                          /* MAX_TIMELINE_COUNT */
                    r[0] = 1;
                    r[1] = G.timelines;
                } else if (p[0] == VPARAM_GUEST_GPU) {
                    r[0] = 1;
                    r[1] = 2;
                }
                ok = reply(c, cmd, r, 2) == 0;
            }
            break;
        case VCMD_SET_LIMITS:
        case VCMD_POOL_SUBSCRIBE:                         /* 0: no error; 0 chunks wanted */
            r[0] = 0;
            ok = c->protocol >= 3 && n == (cmd == VCMD_SET_LIMITS ? 4u : 0u) && reply(c, cmd, r, 1) == 0;
            break;
        case VCMD_CONTEXT_CLOSING:
            ok = c->ctx_inited && n == 0;
            break;
        case VCMD_GET_CAPSET:
            ok = c->protocol >= 3 && n == 2;
            if (ok) {
                u32 words = 1;
                u32 *buf = calloc(1, G.capset_len + 8);

                if (buf == NULL)
                    ok = 0;
                else {
                    buf[0] = p[0] == GP_CAPSET_ID && p[1] == 0;
                    if (buf[0]) {
                        memcpy(buf + 1, G.capset, G.capset_len);
                        words = 1 + G.capset_len / 4;
                    }
                    ok = reply(c, cmd, buf, words) == 0;
                    free(buf);
                }
            }
            break;
        case VCMD_CONTEXT_INIT:
            ok = c->protocol >= 3 && n == 1 && p[0] == GP_CAPSET_ID;
            if (ok && c->ctx_inited)
                break;
            if (ok) {
                int refuse = G.refuse == 3;

                pthread_mutex_lock(&G.mu);
                if (G.max_ctx && G.ctx_live >= G.max_ctx)
                    refuse = 1;
                if (!refuse) {
                    c->ctx_inited = 1;
                    G.ctx_live++;
                }
                pthread_mutex_unlock(&G.mu);
                if (refuse) {
                    free(p);
                    FAIL("refused-init");
                }
                lg(c->id, "context", ",\"capset\":%u", p[0]);
            }
            break;
        case VCMD_RESOURCE_CREATE_BLOB: {
            u64 size = 0, blob_id = 0;
            u32 res = 0, type = 0, flags = 0, bi;
            struct blob *b = NULL;
            int fd = -1;

            ok = c->ctx_inited && n == 6;
            if (!ok)
                break;
            type = p[0];
            flags = p[1];
            size = p[2] | ((u64)p[3] << 32);
            blob_id = p[4] | ((u64)p[5] << 32);
            ok = type == 2 && (flags & ~7u) == 0 && size >= 1 && size <= ((u64)G.max_blob_mib << 20);
            if (!ok)
                break;
            b = calloc(1, sizeof(*b));
            fd = b != NULL ? shm_create(size) : -1;
            if (fd >= 0) {
                void *m = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

                if (m == MAP_FAILED) {
                    close(fd);
                    fd = -1;
                } else {
                    b->map = m;
                    b->size = size;
                    b->blob_id = blob_id;
                    b->flags = flags;
                    gp_fill(b->map, size, GP_PAT_A, blob_id);          /* pattern A is in place before the guest can see the object */
                }
            }
            if (fd < 0) {
                free(b);
                ok = 0;
                lg(c->id, "blob_error", ",\"errno\":%d", errno);
                break;
            }
            pthread_mutex_lock(&G.mu);
            res = ++c->next_res;
            if (res >= c->nblob_cap) {
                u32 cap = c->nblob_cap ? c->nblob_cap * 2 : 64;
                struct blob **nb;

                while (cap <= res)
                    cap *= 2;
                nb = realloc(c->blobs, cap * sizeof(*nb));
                if (nb != NULL) {
                    memset(nb + c->nblob_cap, 0, (cap - c->nblob_cap) * sizeof(*nb));
                    c->blobs = nb;
                    c->nblob_cap = cap;
                }
            }
            if (res < c->nblob_cap) {
                b->res = res;
                c->blobs[res] = b;
                G.blobs_created++;
                G.blobs_live++;
                G.blob_bytes_live += size;
            } else {
                ok = 0;
            }
            pthread_mutex_unlock(&G.mu);
            if (!ok) {
                munmap(b->map, size);
                free(b);
                close(fd);
                break;
            }
            {
                struct stat st;

                memset(&st, 0, sizeof(st));
                fstat(fd, &st);
                lg(c->id, "blob", ",\"res\":%u,\"blob_id\":%llu,\"size\":%llu,\"flags\":%u,\"ino\":%llu,\"fstat_size\":%llu", res, (unsigned long long)blob_id,
                   (unsigned long long)size, flags, (unsigned long long)st.st_ino, (unsigned long long)st.st_size);
            }
            bi = res;
            ok = reply(c, cmd, &bi, 1) == 0 && send_fd(c->fd, fd) == 0;
            close(fd);
            break;
        }
        case VCMD_RESOURCE_UNREF:
            ok = c->ctx_inited && n == 1;
            if (ok) {
                pthread_mutex_lock(&G.mu);
                if (p[0] >= 1 && p[0] < c->nblob_cap && c->blobs[p[0]] != NULL) {
                    struct blob *b = c->blobs[p[0]];
                    char st = blob_state(b);

                    c->blobs[p[0]] = NULL;
                    lg(c->id, "unref", ",\"res\":%u,\"blob_id\":%llu,\"state\":\"%c\"", p[0], (unsigned long long)b->blob_id, st);
                    blob_free(b);
                } else {
                    lg(c->id, "unref", ",\"res\":%u,\"found\":0", p[0]);
                }
                pthread_mutex_unlock(&G.mu);
            }
            break;
        case VCMD_SYNC_CREATE:
            ok = c->ctx_inited && n == 2;
            if (ok) {
                u32 id;

                pthread_mutex_lock(&G.mu);
                for (id = 1; id < c->nsync_cap && c->synclive[id]; id++)
                    ;
                if (syncs_grow(c, id) != 0) {
                    ok = 0;
                } else {
                    c->synclive[id] = 1;
                    c->syncv[id] = p[0] | ((u64)p[1] << 32);
                }
                pthread_mutex_unlock(&G.mu);
                if (ok) {
                    r[0] = id;
                    ok = reply(c, cmd, r, 1) == 0;
                }
            }
            break;
        case VCMD_SYNC_UNREF:
            ok = c->ctx_inited && n == 1;
            if (ok) {
                pthread_mutex_lock(&G.mu);
                if (sync_valid(c, p[0]))
                    c->synclive[p[0]] = 0;
                pthread_mutex_unlock(&G.mu);
            }
            break;
        case VCMD_SYNC_READ:
            ok = c->ctx_inited && n == 1;
            if (ok) {
                pthread_mutex_lock(&G.mu);
                ok = sync_valid(c, p[0]);
                if (ok) {
                    r[0] = (u32)c->syncv[p[0]];
                    r[1] = (u32)(c->syncv[p[0]] >> 32);
                }
                pthread_mutex_unlock(&G.mu);
                if (ok)
                    ok = reply(c, cmd, r, 2) == 0;
            }
            break;
        case VCMD_SYNC_WRITE:
            ok = c->ctx_inited && n == 3;
            if (ok) {
                u64 v = p[1] | ((u64)p[2] << 32);

                pthread_mutex_lock(&G.mu);
                ok = sync_valid(c, p[0]);
                if (ok) {
                    if (v > c->syncv[p[0]])
                        c->syncv[p[0]] = v;
                    G.signals++;
                    lg(c->id, "signal", ",\"ring\":-1,\"sync\":%u,\"value\":%llu", p[0], (unsigned long long)v);
                    check_waits(c);
                }
                pthread_mutex_unlock(&G.mu);
            }
            break;
        case VCMD_SYNC_WAIT: {
            int fds[2];
            u32 i, k = n >= 2 ? (n - 2) / 3 : 0;
            struct wait *w = NULL;

            ok = c->ctx_inited && n >= 5 && (n - 2) % 3 == 0 && k <= MAX_WAIT_SYNCS;
            if (!ok)
                break;
            pthread_mutex_lock(&G.mu);
            for (i = 0; i < k && ok; i++)
                ok = sync_valid(c, p[2 + i * 3]);
            pthread_mutex_unlock(&G.mu);
            if (!ok || pipe(fds) != 0) {
                ok = 0;
                break;
            }
            fcntl(fds[0], F_SETFD, FD_CLOEXEC);
            fcntl(fds[1], F_SETFD, FD_CLOEXEC);
            w = calloc(1, sizeof(*w));
            if (w == NULL) {
                close(fds[0]);
                close(fds[1]);
                ok = 0;
                break;
            }
            w->wfd = fds[1];
            w->n = k;
            w->any = (p[0] & 1u) != 0;
            for (i = 0; i < k; i++) {
                w->id[i] = p[2 + i * 3];
                w->val[i] = p[3 + i * 3] | ((u64)p[4 + i * 3] << 32);
            }
            ok = reply(c, cmd, NULL, 0) == 0 && send_fd(c->fd, fds[0]) == 0;
            close(fds[0]);
            pthread_mutex_lock(&G.mu);
            {
                struct wait **t = &c->waits;

                while (*t != NULL)                       /* oldest first: doorbells of one signal burst are written in the order the waits were made */
                    t = &(*t)->next;
                *t = w;
            }
            lg(c->id, "wait", ",\"sync\":%u,\"value\":%llu,\"count\":%u", w->id[0], (unsigned long long)w->val[0], k);
            check_waits(c);
            pthread_mutex_unlock(&G.mu);
            break;
        }
        case VCMD_SUBMIT_CMD2: {
            u32 count, i;

            ok = c->ctx_inited && n >= 1 && p[0] >= 1 && p[0] <= (n - 1) / 8;
            if (!ok)
                break;
            count = p[0];
            for (i = 0; ok && i < count; i++) {
                const u32 *b = &p[1 + i * 8];
                u32 flags = b[0], coff = b[1], csz = b[2], soff = b[3], scnt = b[4], ring = (flags & 1u) ? b[5] : 0, j;
                struct sub *s;
                u32 op = 0;
                u64 a = 0;
                u64 due = now_ms() + G.delay_ms;
                int held = 0;

                ok = (flags & ~1u) == 0 && b[6] == 0 && b[7] == 0 && ring < MAX_RINGS && ring < G.timelines && coff <= n && csz <= n - coff && soff <= n &&
                     scnt <= (n - soff) / 3 && (coff >= 1 + 8 * count);
                if (!ok)
                    break;
                pthread_mutex_lock(&G.mu);
                for (j = 0; ok && j < scnt; j++)
                    ok = sync_valid(c, p[soff + j * 3]);
                pthread_mutex_unlock(&G.mu);
                if (!ok)
                    break;
                if (csz >= 4 && p[coff] == GP_MAGIC) {
                    op = p[coff + 1];
                    a = p[coff + 2] | ((u64)p[coff + 3] << 32);
                }
                {
                    char head[40];
                    u32 hn = csz < 4 ? csz : 4, k2;

                    head[0] = 0;
                    for (k2 = 0; k2 < hn; k2++)
                        snprintf(head + strlen(head), sizeof(head) - strlen(head), "%08x", p[coff + k2]);
                    lg(c->id, "submit", ",\"ring\":%u,\"cmd_bytes\":%u,\"fnv\":\"%016llx\",\"head\":\"%s\",\"nsync\":%u,\"op\":%u,\"sync\":[%u,%llu]", ring, csz * 4u,
                       (unsigned long long)gp_fnv(&p[coff], (u64)csz * 4u), head, scnt, op, scnt ? p[soff] : 0u,
                       (unsigned long long)(scnt ? (p[soff + 1] | ((u64)p[soff + 2] << 32)) : 0u));
                }
                if (op == GP_OP_DIE_RECV)
                    die_now(c, "die-recv");
                if (op == GP_OP_DELAY)
                    due = now_ms() + (u64)a;
                if (op == GP_OP_HOLD)
                    held = 1;
                pthread_mutex_lock(&G.mu);
                G.submits++;
                {
                    u32 rr;
                    struct sub *q;

                    for (rr = 0; rr < MAX_RINGS; rr++)
                        for (q = c->rh[rr]; q != NULL; q = q->next) {
                            if (q->lag)
                                q->lag--;
                            if (op == GP_OP_RELEASE)
                                q->held = 0;
                        }
                }
                if (scnt || op == GP_OP_BLOBCHECK || op == GP_OP_DIE_EXEC) {
                    s = calloc(1, sizeof(*s));
                    if (s != NULL)
                        s->sp = malloc((scnt ? scnt : 1) * 3u * sizeof(u32));
                    if (s == NULL || s->sp == NULL) {
                        free(s);
                        ok = 0;
                    } else {
                        s->ring = ring;
                        s->nsync = scnt;
                        memcpy(s->sp, &p[soff], (size_t)scnt * 3u * sizeof(u32));
                        s->op = op;
                        s->a = a;
                        s->held = held;
                        s->lag = G.lag;
                        s->due_ms = due;
                        if (c->rt[ring] != NULL)
                            c->rt[ring]->next = s;
                        else
                            c->rh[ring] = s;
                        c->rt[ring] = s;
                        c->npending++;
                    }
                }
                pthread_cond_broadcast(&G.cv);
                pthread_mutex_unlock(&G.mu);
            }
            break;
        }
        default:
            ok = 0;
            break;
        }
        free(p);
        if (!ok) {
            pthread_mutex_lock(&G.mu);
            G.violations++;
            pthread_mutex_unlock(&G.mu);
            lg(c->id, "violation", ",\"cmd\":%u,\"name\":\"%s\",\"len\":%u", cmd, cmd_name(cmd), n);
            FAIL("violation");
        }
    }
out:
    conn_teardown(c, why);
    return NULL;
}

static void *accept_main(void *unused)
{
    (void)unused;
    for (;;) {
        int fd = accept(G.lfd, NULL, NULL), i;
        struct conn *c;
        pthread_t th;
        pthread_attr_t at;

        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            usleep(10000);
            continue;
        }
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        c = calloc(1, sizeof(*c));
        if (c == NULL) {
            close(fd);
            continue;
        }
        c->fd = fd;
        pthread_mutex_lock(&G.mu);
        for (i = 0; i < MAX_CONN && G.conns[i] != NULL; i++)
            ;
        if (i == MAX_CONN) {
            pthread_mutex_unlock(&G.mu);
            free(c);
            close(fd);
            continue;
        }
        c->id = G.nconns_total++;
        G.conns[i] = c;
        G.conns_live++;
        pthread_mutex_unlock(&G.mu);
        lg(c->id, "conn_open", ",\"fd\":%d", fd);
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &at, conn_main, c) != 0)
            conn_teardown(c, "thread");
        pthread_attr_destroy(&at);
    }
    return NULL;
}

static int open_fds(void)
{
    int n = 0, fd, max = (int)sysconf(_SC_OPEN_MAX);

    if (max > 65536)
        max = 65536;
    for (fd = 0; fd < max; fd++)
        if (fcntl(fd, F_GETFD) >= 0)
            n++;
    return n;
}

static void log_stats(void)
{
    pthread_mutex_lock(&G.mu);
    lg(-1, "stats", ",\"conns_total\":%d,\"conns_live\":%llu,\"ctx_live\":%llu,\"cmds\":%llu,\"submits\":%llu,\"signals\":%llu,\"blobs_created\":%llu,\"blobs_live\":%llu,"
       "\"blob_bytes_live\":%llu,\"violations\":%llu,\"open_fds\":%d", G.nconns_total, (unsigned long long)G.conns_live, (unsigned long long)G.ctx_live,
       (unsigned long long)G.cmds, (unsigned long long)G.submits, (unsigned long long)G.signals, (unsigned long long)G.blobs_created,
       (unsigned long long)G.blobs_live, (unsigned long long)G.blob_bytes_live, (unsigned long long)G.violations, open_fds());
    pthread_mutex_unlock(&G.mu);
}

static void usage(void)
{
    fprintf(stderr, "usage: vtest_peer DIR NAME [--delay-ms N] [--lag N] [--die-after N] [--refuse-context[=accept|create|init]] [--capset-file F] [--log FILE]\n"
                    "                  [--max-ctx N] [--timelines N] [--doorbell close|keep] [--max-blob-mib N] [--mode OCTAL]\n"
                    "       vtest_peer --print-capset [--capset-file F]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    const char *dir = NULL, *name = NULL, *capfile = NULL, *logfile = NULL;
    int a, print_capset = 0;
    unsigned mode = 0666;
    struct sockaddr_un un;
    sigset_t set;
    pthread_t acc, eng;
    pthread_condattr_t ca;

    for (a = 1; a < argc; a++) {
        const char *o = argv[a];

        if (!strcmp(o, "--print-capset")) {
            print_capset = 1;
        } else if (!strcmp(o, "--refuse-context") || !strcmp(o, "--refuse-context=accept")) {
            G.refuse = 1;
        } else if (!strcmp(o, "--refuse-context=create")) {
            G.refuse = 2;
        } else if (!strcmp(o, "--refuse-context=init")) {
            G.refuse = 3;
        } else if (a + 1 < argc && !strcmp(o, "--delay-ms")) {
            G.delay_ms = (u32)strtoul(argv[++a], NULL, 0);
        } else if (a + 1 < argc && !strcmp(o, "--lag")) {
            G.lag = (u32)strtoul(argv[++a], NULL, 0);
        } else if (a + 1 < argc && !strcmp(o, "--die-after")) {
            G.die_after = strtoull(argv[++a], NULL, 0);
        } else if (a + 1 < argc && !strcmp(o, "--capset-file")) {
            capfile = argv[++a];
        } else if (a + 1 < argc && !strcmp(o, "--log")) {
            logfile = argv[++a];
        } else if (a + 1 < argc && !strcmp(o, "--max-ctx")) {
            G.max_ctx = (u32)strtoul(argv[++a], NULL, 0);
        } else if (a + 1 < argc && !strcmp(o, "--timelines")) {
            G.timelines = (u32)strtoul(argv[++a], NULL, 0);
            if (G.timelines > MAX_RINGS)
                G.timelines = MAX_RINGS;
        } else if (a + 1 < argc && !strcmp(o, "--doorbell")) {
            const char *v = argv[++a];

            if (!strcmp(v, "keep"))
                G.doorbell_keep = 1;
            else if (!strcmp(v, "close"))
                G.doorbell_keep = 0;
            else
                usage();
        } else if (a + 1 < argc && !strcmp(o, "--max-blob-mib")) {
            G.max_blob_mib = (u32)strtoul(argv[++a], NULL, 0);
        } else if (a + 1 < argc && !strcmp(o, "--mode")) {
            mode = (unsigned)strtoul(argv[++a], NULL, 8);
        } else if (o[0] == '-') {
            usage();
        } else if (dir == NULL) {
            dir = o;
        } else if (name == NULL) {
            name = o;
        } else {
            usage();
        }
    }
    if (capfile != NULL) {
        FILE *f = fopen(capfile, "rb");
        size_t n;

        if (f == NULL) {
            perror(capfile);
            return 1;
        }
        n = fread(G.capset, 1, sizeof(G.capset), f);
        fclose(f);
        if (n == 0 || n % 4 != 0) {
            fprintf(stderr, "capset file must hold a nonzero multiple of 4 bytes (at most 4096)\n");
            return 1;
        }
        G.capset_len = (u32)n;
    } else {
        u32 i;

        for (i = 0; i < GP_CAPSET_BUILTIN_LEN; i++)
            G.capset[i] = gp_capset_byte(i);
        G.capset_len = GP_CAPSET_BUILTIN_LEN;
    }
    if (print_capset) {
        u32 i;

        for (i = 0; i < G.capset_len; i++)
            printf("%02x", G.capset[i]);
        printf("\n");
        return 0;
    }
    if (dir == NULL || name == NULL)
        usage();
    if (logfile != NULL) {
        G.log = fopen(logfile, "w");
        if (G.log == NULL) {
            perror(logfile);
            return 1;
        }
    }
    G.start_ms = now_ms();
    snprintf(G.path, sizeof(G.path), "%s/%s", dir, name);
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    if (strlen(G.path) >= sizeof(un.sun_path)) {
        fprintf(stderr, "socket path too long\n");
        return 1;
    }
    strcpy(un.sun_path, G.path);
    signal(SIGPIPE, SIG_IGN);
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    unlink(G.path);
    G.lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (G.lfd < 0 || bind(G.lfd, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(G.lfd, 64) != 0) {
        perror(G.path);
        return 1;
    }
    chmod(G.path, (mode_t)mode);
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&G.cv, &ca);
    if (pthread_create(&eng, NULL, engine_main, NULL) != 0 || pthread_create(&acc, NULL, accept_main, NULL) != 0) {
        perror("pthread_create");
        return 1;
    }
    printf("{\"fixture\":\"vtest_peer\",\"event\":\"listening\",\"path\":\"%s\",\"pid\":%ld,\"capset_bytes\":%u,\"capset_fnv\":\"%016llx\"}\n", G.path, (long)getpid(),
           G.capset_len, (unsigned long long)gp_fnv(G.capset, G.capset_len));
    fflush(stdout);
    lg(-1, "listening", ",\"pid\":%ld", (long)getpid());
    for (;;) {
        int sig = 0;

        if (sigwait(&set, &sig) != 0)
            continue;
        if (sig == SIGUSR1) {
            log_stats();
            continue;
        }
        log_stats();
        unlink(G.path);
        _exit(0);
    }
}
