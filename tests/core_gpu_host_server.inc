/* core_gpu_host_server.inc - the mock vtest-4 server (one thread per connection, misbehaviour switches, command log).  A piece of tests/core_gpu_host.c (#included in place; not compiled on its own). */
/* ============================================================================================================================================================
 * Part 2: the mock vtest-4 server
 * ============================================================================================================================================================ */

#define SRV_MAXCONN 256
#define SRV_MAXLOG 8192
#define SRV_MAXSYNC 70
#define SRV_MAXWAIT 70
#define SRV_MAXRES 1024

enum { MB_NONE = 0,
       MB_VERSION_REPLY,                         /* PROTOCOL_VERSION answered with another version */
       MB_CAPSET_INVALID,                        /* GET_CAPSET valid = 0 */
       MB_CAPSET_HUGE,                           /* GET_CAPSET reply of more words than any capset may have */
       MB_WRONG_ID,                              /* the reply to `cmd` carries another command id */
       MB_SYNC_ID0,                              /* SYNC_CREATE returns id 0 */
       MB_NO_FD,                                 /* the descriptor message carries no descriptor */
       MB_NONSHM_FD,                             /* the blob descriptor is a pipe */
       MB_SMALL_BLOB,                            /* the blob object is smaller than requested */
       MB_REPLY_WORDS,                           /* the reply to `cmd` announces too many words */
       MB_DIE,                                   /* the connection is closed on receipt of `cmd` */
       MB_HANG,                                  /* `cmd` is never answered (the connection stays open) */
       MB_BLOB_ID0,                              /* RESOURCE_CREATE_BLOB returns resource id 0 */
       MB_MANY_FDS,                              /* the blob/doorbell descriptor message carries 6 descriptors */
       MB_GARBAGE,                               /* the reply to `cmd` is random bytes */
       MB_SHORT_THEN_CLOSE,                      /* half of the reply to `cmd`, then the connection closes */
       MB_UNSOLICITED,                           /* 4 bytes nobody asked for are sent right after the reply to `cmd` */
       MB_BLOB_HDR_THEN_DIE,                    /* RESOURCE_CREATE_BLOB: header and id, no descriptor, then close */
       MB_BLOB_REFUSE_OOM,                       /* reply [0, ENOMEM] without fd (virgl and Venus wire); connection stays live */
       MB_BLOB_REFUSE_INVAL,                     /* reply [0, EINVAL] without fd (virgl and Venus wire); connection stays live */
       MB_RENDERER_REJECT,                       /* a well-framed virgl submit has a vrend decode error */
       MB_RENDERER_DECLINE,                      /* a well-framed virgl submit is declined (SUBMIT_STATUS errno 45: an import vrend cannot serve); the renderer context stays healthy */
       MB_DELAY,                                 /* `cmd` is answered 300 ms late (the connection stays live) */
       MB_FRAGMENT,                              /* split a fixed reply inside both header and body */
       MB_STALL                                  /* after `cmd` was read the server reads NOTHING more (unlike MB_HANG, which drains the socket) until the client closes: the client's next big send blocks */
};

struct srv_log { int conn; u32 cmd, len; u32 *w; };           /* len = payload words (bytes for CREATE_RENDERER); w = a copy of the payload */
struct srv_wait { int used, wfd; u32 id; u64 val; };
struct srv_res { int used; u32 id; int fd; u64 size; int imported; };
struct srv_conn {
    int used, fd, alive, created, version_ok, ctx_inited, id;
    u32 capset_id, last_submit_status;
    u64 pending_bytes;                           /* its chunked runs request in progress */
    u32 pending_have;
    u32 tickets[64], ntickets;                   /* the ids of blobs to come it was given (0x12A) */
    int transfer_status_enabled;                 /* GET_PARAM(0x10A6): raw status precedes every GET/PUT result */
    int renderer_in_error;                       /* vrend marks its own GL context sticky on decode error */
    pthread_t th;
    u32 nsync;
    u64 syncv[SRV_MAXSYNC];
    struct srv_wait waits[SRV_MAXWAIT];
    struct srv_res res[SRV_MAXRES];
    u32 next_res;
    u32 draw_id, draw_color;                     /* test-only fake vrend draw, made visible at the writer's fence */
    u64 work_seq, retired_seq;                   /* native work the stream has started / the renderer has retired (a proof waits for the work started before its request) */
    struct { u32 id, number; int status; u64 snap; } rlist[VT_RETIRE_LIST_MAX];   /* RETIRE_LIST: the entries of the last frame */
    u32 nrlist;
    struct { u32 frame; u64 work; } rseq[64];    /* work_seq when a RETIRE_LIST frame arrived, one entry per change, the newest at nrseq - 1 */
    u32 nrseq;
    u64 ret_nonce, ret_snap;                     /* the proof in progress and the work_seq when its request arrived */
    u32 jit;                                     /* S.proof_jitter: this connection's own pseudo-random state */
    u32 reply_as;                                /* nonzero: srv_reply answers under this command (a request served by another command's handler) */
};

static struct {
    pthread_mutex_t mu;
    pthread_mutex_t mbmu;                        /* the misbehaviour state (srv_mb may be called with `mu` held) */
    int lfd, running, closing;
    pthread_t acc;
    char path[160];
    struct srv_conn conns[SRV_MAXCONN];
    int nconns;
    struct srv_log log[SRV_MAXLOG];
    int nlog;
    /* behaviour */
    u8 cap[4096];
    u32 cap_len;
    u32 timelines;                               /* GET_PARAM value; 0 = the parameter is not valid */
    int refuse;                                  /* accept, then close at once */
    int mb, mb_cmd, mb_count;                    /* misbehaviour kind, the command it applies to, how many times */
    int keepalive;                               /* doorbell write ends stay open after the connection dies (eventfd semantics) */
    int fence_auto;                              /* retire every submitted sync point at once */
    int slow_ms;                                 /* delay before every reply */
    int stream_delay_ms;                         /* execute a submitted vrend command stream this many ms after receiving it (the transfer then runs late) */
    int stream_exec;                             /* command streams executed so far */
    int runs_support;                            /* GET_PARAM(0x10A1) answers 1 and RESOURCE_ATTACH_RUNS (0x10A) works: the fake renderer's iov is the test guest RAM itself */
    int scanout_support;                         /* GET_PARAM(0x10A4) answers 1 and SCANOUT_EXPORT (0x10B) / SCANOUT_RELEASE (0x10C) work (the zero-copy presentation) */
    int scanout_status;                          /* nonzero: the next SCANOUT_EXPORT answers this errno */
    int hung_conn;                               /* the connection MB_HANG last silenced (+1; 0 = none) */
    int blob_export_status;                      /* nonzero: the next Venus SCANOUT_BLOB_EXPORT (0x111) answers this errno */
    int scanout_dumb_total, scanout_dumb_have;   /* the fake server's dumb-pages export in progress */
    u32 scanout_dumb_id;
    u32 scanout_dumb_w, scanout_dumb_h, scanout_dumb_stride, scanout_dumb_fmt;
    int scanout_live;                            /* exported images not yet released */
    struct { int conn; u32 id, handle; } scanout_alias[32];
    int retire_missing, retire_hold_kind, retire_hold_conn, retire_fault;
    int retire_lists;                            /* GET_PARAM(0x10A8) answers [1, 64] and RETIRE_LIST (0x129) works; 0 = a server that knows neither */
    int retire_lost;                             /* GET_PARAM(0x10A9) answers [1, 1] and the kind LOST (8) works */
    int programs;                                /* GET_PARAM(0x10AB) answers [1, 1]: CONTEXT_INIT(4) names the program */
    u32 list_stuck;                              /* the RETIRE_LIST entry of this resource id stays pending */
    int gpu_hold;                                /* conn id + 1: that stream's renderer retires nothing by itself (srv_gpu_retire_upto); 0 = it keeps up */
    int proof_jitter;                            /* percent of proof polls (REF / BACKING / OWNER) answered PENDING although the renderer has retired the work: a slow renderer */
    int submit_status_support;                   /* GET_PARAM(0x10A2) valid=1 value=1; old servers answer invalid */
    int submit_status_probe_drop;                /* old server closes once on unknown 0x10A2; client must reconnect */
    int submit_status_reply_errno;               /* one raw gpud-framed 0x109 reply override; -1 uses renderer result */
    int transfer_reply_errno;                    /* one GET error after layout validation; socket stays connected */
    int submit_status_reply_fault;               /* one raw reply: 1 wrong command id; 2 zero payload words */
    int runs_status;                             /* force this status in the ATTACH_RUNS reply of the chunk with index runs_status_at (0 = the server's own checks) */
    u32 runs_status_at;
    int import_support;                          /* S1: GET_PARAM(0x100) answers 1 and RESOURCE_IMPORT works; resource ids are then unique across connections */
    int import_status;                           /* S1: force this status in the RESOURCE_IMPORT reply (0 = the server's own checks) */
    int import_gate;                             /* S1: RESOURCE_IMPORT is not answered while nonzero (the producer's GPU work has not finished) */
    int status_gate;                             /* SUBMIT_STATUS is not answered while nonzero (gate_cmd can hold another command meanwhile) */
    u32 gate_cmd;                                /* a connection that read this command neither handles it nor reads further while it stays set (0 = none) */
    u32 gate_capset;                             /* gate_cmd holds only connections of this capset (0 = all) */
    int virgl_mode;                              /* fake vrend with global 3D ids and pixel transfers */
    int rb_delay_ms;                            /* hold only virgl GET after decoding, without blocking any other vtest socket */
    int rb_active;                              /* the delayed GET is inside the server */
    int rb_gate, rb_arrived, rb_released;         /* gated GET replies, protected by mu */
    int virgl_cap_probe_fault;                  /* 1 = silent on id 1/2, 2 = close on id 1/2; Venus remains valid */
    u32 fake_draw_id, fake_draw_color;           /* 0 disables fake rendering outside the focused scanout tests */
    int pd_on, pd_submit_us;                     /* display-pipeline model (core_gpu_host_pipe.inc): the server's CPU path of one SUBMIT_CMD2 (the next command of the connection waits for it) and the modelled GPU: each fence retires pd_gpu_us[connection] after the GPU is free */
    int pd_gpu_us[16];
} S = { .mu = PTHREAD_MUTEX_INITIALIZER, .mbmu = PTHREAD_MUTEX_INITIALIZER, .lfd = -1 };
static pthread_cond_t rb_cv = PTHREAD_COND_INITIALIZER;

/* Hold the next n GET replies until released by the guest-side test. */
static void srv_rb_gate(int n)
{
    pthread_mutex_lock(&S.mu);
    S.rb_gate = n;
    pthread_mutex_unlock(&S.mu);
}

static int srv_rb_wait(int n)
{
    struct timespec deadline;
    int reached, e = 0;

    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 4;                        /* failure bound, not a latency assertion */
    pthread_mutex_lock(&S.mu);
    while (S.rb_arrived < n && e == 0)
        e = pthread_cond_timedwait(&rb_cv, &S.mu, &deadline);
    reached = S.rb_arrived >= n;
    pthread_mutex_unlock(&S.mu);
    return reached;
}

static void srv_rb_release(int n)
{
    pthread_mutex_lock(&S.mu);
    S.rb_released = n;
    pthread_cond_broadcast(&rb_cv);
    pthread_mutex_unlock(&S.mu);
}

static int keep_fds[512], nkeep;                 /* write ends kept alive on purpose */

static void srv_set_cap(u32 variant)
{
    u32 i;

    pthread_mutex_lock(&S.mu);
    S.cap_len = 44;                              /* a Venus-sized capset */
    for (i = 0; i < S.cap_len; i++)
        S.cap[i] = (u8)(0x40 + variant * 17u + i * 3u);
    pthread_mutex_unlock(&S.mu);
}

static void srv_misbehave(int kind, int cmd, int count)
{
    pthread_mutex_lock(&S.mbmu);
    S.mb = kind;
    S.mb_cmd = cmd;
    S.mb_count = count;
    pthread_mutex_unlock(&S.mbmu);
}

/* true when misbehaviour `kind` applies to `cmd` now (consumes one count) */
static int srv_mb(int kind, int cmd)
{
    int r = 0;

    pthread_mutex_lock(&S.mbmu);
    if (S.mb == kind && S.mb_count > 0 && (S.mb_cmd == 0 || S.mb_cmd == cmd)) {
        S.mb_count--;
        r = 1;
    }
    pthread_mutex_unlock(&S.mbmu);
    return r;
}

static int srv_send_all(int fd, const void *b, size_t n)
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

static int srv_recv_all(int fd, void *b, size_t n)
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

static int srv_send_fds(int sock, const int *fds, int nfds)
{
    char byte = 0, control[CMSG_SPACE(sizeof(int) * 8)];
    struct iovec iov = { &byte, 1 };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
    struct cmsghdr *cm;
    ssize_t n;

    if (nfds > 0) {
        memset(control, 0, sizeof(control));
        msg.msg_control = control;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)nfds);
        cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)nfds);
        memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t)nfds);
    }
    n = sendmsg(sock, &msg, MSG_NOSIGNAL);
    return n == 1 ? 0 : -1;
}

static void srv_reply(struct srv_conn *c, u32 cmd, const void *data, u32 words)
{
    u32 h[2];
    int junk;

    if (c->reply_as != 0)
        cmd = c->reply_as;
    junk = srv_mb(MB_GARBAGE, (int)cmd);

    if (__atomic_load_n(&S.slow_ms, __ATOMIC_RELAXED))
        usleep((useconds_t)__atomic_load_n(&S.slow_ms, __ATOMIC_RELAXED) * 1000);
    if (srv_mb(MB_WRONG_ID, (int)cmd))
        cmd ^= 0x100;
    if (srv_mb(MB_REPLY_WORDS, (int)cmd))
        words = 0x7ffffff0u;
    h[0] = words;
    h[1] = cmd;
    if (junk) {
        u32 g[6] = { 0xdeadbeef, 0x12345678, 0xffffffffu, 7, 0, 99 };

        srv_send_all(c->fd, g, sizeof(g));
        return;
    }
    if (srv_mb(MB_SHORT_THEN_CLOSE, (int)cmd)) {
        srv_send_all(c->fd, h, 5);
        shutdown(c->fd, SHUT_RDWR);
        return;
    }
    if (srv_mb(MB_FRAGMENT, (int)cmd)) {
        if (words != 1)
            abort();
        srv_send_all(c->fd, h, 5);
        usleep(25000);
        srv_send_all(c->fd, (const u8 *)h + 5, 3);
        srv_send_all(c->fd, data, 2);
        usleep(25000);
        srv_send_all(c->fd, (const u8 *)data + 2, 2);
        return;
    }
    srv_send_all(c->fd, h, sizeof(h));
    if (words && words < 0x1000)
        srv_send_all(c->fd, data, words * 4u);
    if (srv_mb(MB_UNSOLICITED, (int)cmd)) {
        u32 x = 0x55aa55aa;

        srv_send_all(c->fd, &x, 4);
    }
}

static void srv_check_waits(struct srv_conn *c)
{
    u32 i;

    for (i = 0; i < SRV_MAXWAIT; i++) {
        struct srv_wait *w = &c->waits[i];

        if (w->used && c->syncv[w->id] >= w->val) {
            char one = 1;
            ssize_t r = write(w->wfd, &one, 1);

            (void)r;
            if (!__atomic_load_n(&S.keepalive, __ATOMIC_RELAXED))
                close(w->wfd);
            else if (nkeep < 512)
                keep_fds[nkeep++] = w->wfd;
            else
                close(w->wfd);
            w->used = 0;
        }
    }
}

static void srv_log_cmd(struct srv_conn *c, u32 cmd, u32 len, const u32 *payload, u32 nbytes)
{
    pthread_mutex_lock(&S.mu);
    if (S.nlog < SRV_MAXLOG) {
        struct srv_log *l = &S.log[S.nlog++];

        l->conn = c->id;
        l->cmd = cmd;
        l->len = len;
        l->w = malloc(nbytes + 4);
        if (nbytes)
            memcpy(l->w, payload, nbytes);
    }
    pthread_mutex_unlock(&S.mu);
}

static u8 blob_byte(u64 blob_id, u64 i) { return (u8)(blob_id * 7u + i * 13u + 1u); }
static u32 g_global_res;                         /* S1: the server-wide resource counter */
static struct { u32 id; dev_t dev; ino_t ino; } g_obj_reg[4096];       /* S1: the object behind every server-wide resource id (survives its creator's connection, like the real server's SHM object) */
static int g_obj_nreg;

/* ONE data byte with SCM_RIGHTS (the descriptor message of S1's RESOURCE_IMPORT).  Returns the descriptor or -1; any extra descriptor is closed. */
static int srv_recv_fd(int sock)
{
    char byte, control[CMSG_SPACE(sizeof(int) * 8)];
    struct iovec iov = { &byte, 1 };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    struct cmsghdr *cm;
    int fd = -1;

    if (recvmsg(sock, &msg, 0) != 1)
        return -1;
    for (cm = CMSG_FIRSTHDR(&msg); cm != NULL; cm = CMSG_NXTHDR(&msg, cm))
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            size_t i, k = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);

            for (i = 0; i < k; i++) {
                int got;

                memcpy(&got, CMSG_DATA(cm) + i * sizeof(int), sizeof(int));
                if (fd < 0)
                    fd = got;
                else
                    close(got);
            }
        }
    return fd;
}
static u64 g_last_blob_id;
#include "core_gpu_host_virgl_server.inc"
#include "core_gpu_host_guest.inc"

#if LKL_PDISP_TESTS
static void pd_retire_later(int conn, u32 sync, u64 value);       /* core_gpu_host_pipe.inc: the modelled GPU retires the sync point later */
#else
static void pd_retire_later(int conn, u32 sync, u64 value) { (void)conn; (void)sync; (void)value; }    /* S.pd_on stays 0 outside the display-pipeline tests */
#endif

static void *srv_conn_main(void *arg)
{
    struct srv_conn *c = arg;
    u32 h[2];

    if (__atomic_load_n(&S.refuse, __ATOMIC_RELAXED))
        goto done;
    for (;;) {
        u32 *p = NULL, n, cmd, bytes;

        if (srv_recv_all(c->fd, h, sizeof(h)) != 0)
            break;
        n = h[0];
        cmd = h[1];
        bytes = cmd == 8 ? n : (cmd == 4 || cmd == 5) ? 44u :
                cmd == 0x106 ? 16u : n * 4u;
        if (n > (cmd == 0x106 ? 4u + (64u << 20) / 4u :
                 cmd == 5 ? 11u + (64u << 20) / 4u : (4u << 20)) ||
            (bytes && !(p = malloc(bytes))))
            break;
        if (bytes && srv_recv_all(c->fd, p, bytes) != 0) {
            free(p);
            break;
        }
        srv_log_cmd(c, cmd, n, p, bytes);
        while (__atomic_load_n(&S.gate_cmd, __ATOMIC_SEQ_CST) == cmd && (__atomic_load_n(&S.gate_capset, __ATOMIC_SEQ_CST) == 0 || __atomic_load_n(&S.gate_capset, __ATOMIC_SEQ_CST) == c->capset_id))
            usleep(1000);
        if (srv_mb(MB_DIE, (int)cmd)) {
            free(p);
            break;
        }
        if (srv_mb(MB_DELAY, (int)cmd))
            usleep(300000);
        if (srv_mb(MB_STALL, (int)cmd)) {
            struct pollfd pf = { .fd = c->fd, .events = POLLRDHUP };

            while (poll(&pf, 1, -1) >= 0 && (pf.revents & (POLLHUP | POLLRDHUP | POLLERR)) == 0)
                ;
            free(p);
            break;
        }
        if (srv_mb(MB_HANG, (int)cmd)) {            /* never answer: wait until the connection is closed from our side */
            char b;

            __atomic_store_n(&S.hung_conn, c->id + 1, __ATOMIC_SEQ_CST);

            while (recv(c->fd, &b, 1, 0) > 0)
                ;
            free(p);
            break;
        }
        {
            int ok = 1;
            u32 r[8];

            switch (cmd) {
            case 8:
                ok = !c->created && n >= 1 && n <= 256 && ((char *)p)[n - 1] == 0;
                c->created = 1;
                break;
            case 11:
                ok = c->created && n == 1 && p[0] == 4;
                if (ok) {
                    c->version_ok = 1;
                    r[0] = srv_mb(MB_VERSION_REPLY, 11) ? 3u : p[0];
                    srv_reply(c, cmd, r, 1);
                }
                break;
            case 15:
                ok = c->version_ok && n == 1;
                if (ok) {
                    if (p[0] == 0x10A2 &&
                        __atomic_exchange_n(&S.submit_status_probe_drop, 0, __ATOMIC_SEQ_CST)) {
                        ok = 0;
                        break;
                    }
                    if (p[0] == 0x100 && __atomic_load_n(&S.import_support, __ATOMIC_RELAXED)) {
                        r[0] = 1;
                        r[1] = 1;
                    } else if (p[0] == 0x10A7) {
                        r[0] = !__atomic_load_n(&G.missing, __ATOMIC_RELAXED);
                        r[1] = 2 * r[0];                                                  /* guest memory (core_gpu_host_guest.inc) */
                    } else if (p[0] == 0x10A4 && __atomic_load_n(&S.scanout_support, __ATOMIC_RELAXED)) {
                        r[0] = 1;
                        r[1] = (u32)__atomic_load_n(&S.scanout_support, __ATOMIC_RELAXED);    /* 1 = 3D images, 2 = 3D + dumb pages */
                    } else if (p[0] == 0x10A1 && __atomic_load_n(&S.runs_support, __ATOMIC_RELAXED)) {
                        r[0] = 1;
                        r[1] = 1;
                    } else if (p[0] == 0x10A2 && __atomic_load_n(&S.submit_status_support, __ATOMIC_RELAXED)) {
                        r[0] = 1;
                        r[1] = 1;
                    } else if (p[0] == 0x10A6) {
                        c->transfer_status_enabled = 1;
                        r[0] = 1;
                        r[1] = 1;
                    } else if (p[0] == 0x10A5 && !__atomic_load_n(&S.retire_missing, __ATOMIC_RELAXED)) {
                        r[0] = 1;
                        r[1] = 3;
                    } else if (p[0] == 0x10A8 && __atomic_load_n(&S.retire_lists, __ATOMIC_RELAXED)) {
                        r[0] = 1;
                        r[1] = VT_RETIRE_LIST_MAX;
                    } else if (p[0] == 0x10AA && __atomic_load_n(&G.tickets, __ATOMIC_RELAXED)) {
                        r[0] = 1;
                        r[1] = 64;
                    } else if (p[0] == 0x10AB && __atomic_load_n(&S.programs, __ATOMIC_RELAXED)) {
                        r[0] = 1;
                        r[1] = 1;
                    } else if (p[0] == 0x10A9 && __atomic_load_n(&S.retire_lost, __ATOMIC_RELAXED)) {
                        r[0] = 1;
                        r[1] = 1;
                    } else {
                        r[0] = p[0] == 1 && __atomic_load_n(&S.timelines, __ATOMIC_RELAXED) != 0;
                        r[1] = r[0] ? __atomic_load_n(&S.timelines, __ATOMIC_RELAXED) : 0;
                    }
                    srv_reply(c, cmd, r, 2);
                }
                break;
            case 16: {
                u32 words, *caps;
                int invalid, huge;

                ok = c->version_ok && n == 2;
                if (!ok)
                    break;
                if (p[0] != 4) {
                    int fault = __atomic_exchange_n(&S.virgl_cap_probe_fault, 0, __ATOMIC_SEQ_CST);

                    if (fault == 1) {
                        char b;

                        while (recv(c->fd, &b, 1, 0) > 0)
                            ;
                        ok = 0;
                        break;
                    }
                    if (fault == 2) {
                        ok = 0;
                        break;
                    }
                }
                invalid = srv_mb(MB_CAPSET_INVALID, 16);
                if (p[0] == 4 && __atomic_load_n(&G.venus_after_limits, __ATOMIC_RELAXED) && __atomic_load_n(&G.limits_n, __ATOMIC_RELAXED) == 0)
                    invalid = 1;
                huge = srv_mb(MB_CAPSET_HUGE, 16);
                pthread_mutex_lock(&S.mu);
                words = 1 + (p[0] == 4 ? S.cap_len : p[0] == 1 ? 308u : 1408u) / 4;
                caps = calloc(1, words * 4u + 4);
                caps[0] = !invalid && p[1] == 0 &&
                          (p[0] == 4 || (S.virgl_mode && (p[0] == 1 || p[0] == 2)));
                if (p[0] == 4)
                    memcpy(caps + 1, S.cap, S.cap_len);
                else
                    for (u32 ci = 0; ci < (words - 1) * 4; ci++)
                        ((u8 *)(caps + 1))[ci] = (u8)(p[0] * 23u + ci);
                pthread_mutex_unlock(&S.mu);
                if (!caps[0])
                    words = 1;
                if (huge)
                    words = 1u + 8192u / 4u;
                if (words > 1u + 4096u / 4u && words < 0x1000) {
                    u32 *big = calloc(1, words * 4u);

                    big[0] = 1;
                    srv_reply(c, cmd, big, words);
                    free(big);
                } else {
                    srv_reply(c, cmd, caps, words);
                }
                free(caps);
                break;
            }
            case 17:
                ok = c->version_ok && (n == 1 || (n == 3 && p[0] == 4 && __atomic_load_n(&S.programs, __ATOMIC_RELAXED))) && !c->ctx_inited &&
                     (p[0] == 4 || (S.virgl_mode && (p[0] == 1 || p[0] == 2)));
                if (ok) {
                    c->ctx_inited = 1;
                    c->capset_id = p[0];
                }
                break;
            case 19:
                ok = c->ctx_inited && n == 2 && c->nsync + 1 < SRV_MAXSYNC;
                if (ok) {
                    int id0 = srv_mb(MB_SYNC_ID0, 19);

                    pthread_mutex_lock(&S.mu);
                    c->nsync++;
                    c->syncv[c->nsync] = p[0] | ((u64)p[1] << 32);
                    r[0] = id0 ? 0u : c->nsync;
                    pthread_mutex_unlock(&S.mu);
                    srv_reply(c, cmd, r, 1);
                }
                break;
            case 24: {                                  /* SUBMIT_CMD2: [count][batches][cmd words][sync triples] */
                u32 i;

                if (c->ctx_inited && c->capset_id != 4)
                    __atomic_add_fetch(&c->work_seq, 1, __ATOMIC_SEQ_CST);       /* one native span started */
                c->last_submit_status = 0;
                if (c->capset_id != 4 && srv_mb(MB_RENDERER_REJECT, 24))
                    c->renderer_in_error = 1;
                if (c->capset_id != 4 && !c->renderer_in_error && srv_mb(MB_RENDERER_DECLINE, 24)) {
                    c->last_submit_status = 45;      /* EOPNOTSUPP as the console's FreeBSD numbers it, whatever this host's EOPNOTSUPP is: the renderer declines, nothing is poisoned */
                    break;
                }
                if (c->capset_id != 4 && c->renderer_in_error) {
                    c->last_submit_status = EINVAL;
                    break;
                }

                ok = c->ctx_inited && n >= 1 && p[0] <= (n - 1) / 8;
                if (ok && __atomic_load_n(&S.pd_on, __ATOMIC_RELAXED) && __atomic_load_n(&S.pd_submit_us, __ATOMIC_RELAXED) > 0)
                    usleep((useconds_t)S.pd_submit_us);
                for (i = 0; ok && i < p[0]; i++) {
                    u32 *b = &p[1 + i * 8], j;

                    ok = b[0] == 1 && b[5] < 64 && b[6] == 0 && b[7] == 0 && b[1] <= n && b[2] <= n - b[1] && b[3] <= n && b[4] <= (n - b[3]) / 3;
                    if (ok && c->capset_id != 4) {
                        if (__atomic_load_n(&S.stream_delay_ms, __ATOMIC_RELAXED) != 0)
                            sleep_ms(__atomic_load_n(&S.stream_delay_ms, __ATOMIC_RELAXED));
                        pthread_mutex_lock(&S.mu);
                        ok = srv_virgl_stream_locked(c, &p[b[1]], b[2]);

                        for (j = 0; j < b[2] && p[b[1] + j] == 0; j++)
                            ;                       /* one or several (merged) streams of one zero word */
                        if (ok && S.fake_draw_id && b[2] != 0 && j == b[2] &&
                            srv_virgl_has_ref(c, S.fake_draw_id)) {
                            c->draw_id = S.fake_draw_id;
                            c->draw_color = S.fake_draw_color;
                        }
                        pthread_mutex_unlock(&S.mu);
                    }
                    for (j = 0; ok && j < b[4]; j++) {
                        u32 *sp = &p[b[3] + j * 3];

                        ok = sp[0] >= 1 && sp[0] <= c->nsync;
                        if (ok && __atomic_load_n(&S.pd_on, __ATOMIC_RELAXED))
                            pd_retire_later(c->id, sp[0], sp[1] | ((u64)sp[2] << 32));
                        if (ok && __atomic_load_n(&S.fence_auto, __ATOMIC_RELAXED)) {
                            pthread_mutex_lock(&S.mu);
                            c->syncv[sp[0]] = sp[1] | ((u64)sp[2] << 32);
                            srv_virgl_finish_draw_locked(c);
                            srv_check_waits(c);
                            pthread_mutex_unlock(&S.mu);
                        }
                    }
                }
                break;
            }
            case 0x109: { /* gpud reply(c,cmd,r,1): exactly [1, 0x109, status] */
                while (__atomic_load_n(&S.status_gate, __ATOMIC_SEQ_CST))
                    usleep(1000);
                int forced = __atomic_exchange_n(&S.submit_status_reply_errno, -1, __ATOMIC_SEQ_CST);
                int fault = __atomic_exchange_n(&S.submit_status_reply_fault, 0, __ATOMIC_SEQ_CST);
                u32 wire[3] = {1, 0x109, forced >= 0 ? (u32)forced : c->last_submit_status};

                ok = c->ctx_inited && c->capset_id != 4 && n == 0 &&
                     __atomic_load_n(&S.submit_status_support, __ATOMIC_RELAXED);
                if (ok) {
                    c->last_submit_status = 0;   /* read-and-clear even when injection overrides */
                    if (fault == 1)
                        wire[1] = 0x10b;         /* garbled reply opcode */
                    else if (fault == 2)
                        wire[0] = 0;             /* short reply: zero payload words */
                    if (fault)
                        srv_send_all(c->fd, wire, fault == 2 ? 8 : sizeof(wire));
                    else
                        srv_reply(c, cmd, &wire[2], 1);
                }
                break;
            }
            case 21:                                    /* SYNC_READ: [id] -> reply [value lo, hi] */
                ok = c->ctx_inited && n == 1 && p[0] >= 1 && p[0] <= c->nsync;
                if (ok) {
                    u32 v[2];

                    pthread_mutex_lock(&S.mu);
                    v[0] = (u32)c->syncv[p[0]];
                    v[1] = (u32)(c->syncv[p[0]] >> 32);
                    pthread_mutex_unlock(&S.mu);
                    srv_reply(c, cmd, v, 2);
                }
                break;
            case 23: {                                  /* SYNC_WAIT: reply (no data) + a pipe read end as the doorbell */
                int fds[2], k, nsend = 1, extra[8], ne = 0;
                u32 i;

                ok = c->ctx_inited && n >= 5 && (n - 2) % 3 == 0 && p[0] == 0 && p[1] == 0xffffffffu && p[2] >= 1 && p[2] <= c->nsync;
                if (!ok || pipe(fds) != 0)
                    break;
                fcntl(fds[0], F_SETFD, FD_CLOEXEC);
                fcntl(fds[1], F_SETFD, FD_CLOEXEC);
                srv_reply(c, cmd, NULL, 0);
                if (srv_mb(MB_NO_FD, 23)) {
                    char b = 0;

                    send(c->fd, &b, 1, MSG_NOSIGNAL);
                    close(fds[0]);
                    close(fds[1]);
                    break;
                }
                extra[ne++] = fds[0];
                if (srv_mb(MB_MANY_FDS, 23))
                    for (k = 0; k < 5; k++)
                        extra[ne++] = dup(fds[0]);
                nsend = ne;
                srv_send_fds(c->fd, extra, nsend);
                for (k = 0; k < ne; k++)
                    close(extra[k]);
                pthread_mutex_lock(&S.mu);
                for (i = 0; i < SRV_MAXWAIT; i++)
                    if (!c->waits[i].used) {
                        c->waits[i].used = 1;
                        c->waits[i].wfd = fds[1];
                        c->waits[i].id = p[2];
                        c->waits[i].val = p[3] | ((u64)p[4] << 32);
                        break;
                    }
                if (i == SRV_MAXWAIT)
                    close(fds[1]);
                srv_check_waits(c);
                pthread_mutex_unlock(&S.mu);
                break;
            }
            case 18: {                                  /* RESOURCE_CREATE_BLOB */
                u64 size, blob_id;
                int fd = -1, k, nsend = 1, fl[8], virgl = c->capset_id == 1 || c->capset_id == 2;
                u32 i;

                ok = c->ctx_inited && n == (virgl ? 7u : 6u) && p[0] == 2;
                if (!ok)
                    break;
                if (srv_mb(MB_BLOB_REFUSE_OOM, 18)) {
                    r[0] = 0; r[1] = ENOMEM;
                    srv_reply(c, cmd, r, 2);
                    break;
                }
                if (srv_mb(MB_BLOB_REFUSE_INVAL, 18)) {
                    r[0] = 0; r[1] = EINVAL;
                    srv_reply(c, cmd, r, 2);
                    break;
                }
                if (virgl && (p[6] == 0 || p[6] >= 0x80000000u)) {
                    r[0] = 0; r[1] = EINVAL;
                    srv_reply(c, cmd, r, 2);
                    break;
                }
                size = p[2] | ((u64)p[3] << 32);
                blob_id = p[4] | ((u64)p[5] << 32);
                __atomic_store_n(&g_last_blob_id, blob_id, __ATOMIC_SEQ_CST);
                if (srv_mb(MB_BLOB_HDR_THEN_DIE, 18)) {
                    r[0] = 1;
                    srv_reply(c, cmd, r, 1);
                    ok = 0;
                    break;
                }
                if (srv_mb(MB_NONSHM_FD, 18)) {
                    int pf[2];

                    if (pipe(pf) == 0) {
                        fd = pf[0];
                        close(pf[1]);
                    }
                } else {
                    struct stat st;
                    u64 osize = srv_mb(MB_SMALL_BLOB, 18) ? (size > 4096 ? size - 4096 : 1) : size;
                    u64 q;
                    u8 *m;

                    fd = memfd_create("blob", MFD_CLOEXEC);
                    if (fd < 0 || ftruncate(fd, (off_t)osize) != 0)
                        break;
                    m = mmap(NULL, osize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                    if (m != MAP_FAILED) {
                        for (q = 0; q < osize && q < (1u << 20); q++)             /* big blobs stay sparse */
                            m[q] = blob_byte(blob_id, q);
                        munmap(m, osize);
                    }
                    fstat(fd, &st);
                    pthread_mutex_lock(&fmu);
                    if (shm_nreg < 131072) {
                        shm_reg[shm_nreg].dev = st.st_dev;
                        shm_reg[shm_nreg].ino = st.st_ino;
                        shm_nreg++;
                    }
                    pthread_mutex_unlock(&fmu);
                }
                pthread_mutex_lock(&S.mu);
                c->next_res = virgl ? p[6] :
                              S.virgl_mode ? (0x80000000u | ++g_global_res) :
                              __atomic_load_n(&S.import_support, __ATOMIC_RELAXED) ? ++g_global_res : c->next_res + 1;
                if (__atomic_load_n(&S.import_support, __ATOMIC_RELAXED) && g_obj_nreg < 4096) {
                    struct stat ost;

                    if (fstat(fd, &ost) == 0) {
                        g_obj_reg[g_obj_nreg].id = c->next_res;
                        g_obj_reg[g_obj_nreg].dev = ost.st_dev;
                        g_obj_reg[g_obj_nreg].ino = ost.st_ino;
                        g_obj_nreg++;
                    }
                }
                r[0] = srv_mb(MB_BLOB_ID0, 18) ? 0u : c->next_res;
                for (i = 0; i < SRV_MAXRES; i++)
                    if (!c->res[i].used) {
                        c->res[i].used = 1;
                        c->res[i].imported = 0;
                        c->res[i].id = c->next_res;
                        c->res[i].fd = dup(fd);
                        c->res[i].size = size;
                        break;
                    }
                pthread_mutex_unlock(&S.mu);
                srv_reply(c, cmd, r, 1);
                fl[0] = fd;
                if (srv_mb(MB_NO_FD, 18)) {
                    char b = 0;

                    send(c->fd, &b, 1, MSG_NOSIGNAL);
                } else {
                    int many = srv_mb(MB_MANY_FDS, 18);

                    if (many)
                        for (k = 1; k < 6; k++)
                            fl[k] = dup(fd);
                    nsend = many ? 6 : 1;
                    srv_send_fds(c->fd, fl, nsend);
                    if (many)
                        for (k = 1; k < 6; k++)
                            close(fl[k]);
                }
                close(fd);
                break;
            }
            case 0x100: {                               /* RESOURCE_IMPORT [id, size lo, size hi, 0] + the descriptor message */
                while (__atomic_load_n(&S.import_gate, __ATOMIC_SEQ_CST))
                    usleep(1000);
                struct stat st;
                u64 size;
                int fd, k, found = 0;
                u32 i, status = 0;

                ok = c->ctx_inited && n == 4 && __atomic_load_n(&S.import_support, __ATOMIC_RELAXED);
                if (!ok)
                    break;
                if (p[3] == 1) {                        /* a guest-page blob: no descriptor, registered server-wide under its id */
                    pthread_mutex_lock(&S.mu);
                    status = (u32)__atomic_load_n(&S.import_status, __ATOMIC_RELAXED);
                    if (status == 0 && !srv_guest_blob_live_locked(p[0]))
                        status = ENOENT;
                    for (i = 0; i < SRV_MAXRES && status == 0; i++)
                        if (c->res[i].used && c->res[i].id == p[0])
                            status = 17;
                    if (status == 0) {
                        for (i = 0; i < SRV_MAXRES && c->res[i].used; i++)
                            ;
                        if (i == SRV_MAXRES) {
                            status = 12;
                        } else {
                            c->res[i].used = 1;
                            c->res[i].imported = 1;
                            c->res[i].id = p[0];
                            c->res[i].fd = -3;
                            c->res[i].size = p[1] | ((u64)p[2] << 32);
                        }
                    }
                    pthread_mutex_unlock(&S.mu);
                    r[0] = status;
                    srv_reply(c, cmd, r, 1);
                    break;
                }
                fd = srv_recv_fd(c->fd);
                if (fd < 0) {
                    ok = 0;
                    break;
                }
                size = p[1] | ((u64)p[2] << 32);
                if (__atomic_load_n(&S.import_status, __ATOMIC_RELAXED) != 0)
                    status = (u32)__atomic_load_n(&S.import_status, __ATOMIC_RELAXED);     /* a forced verdict registers nothing */
                else if (fstat(fd, &st) != 0 || p[0] == 0 || size == 0 || (u64)st.st_size < size || p[3] != 0)
                    status = 22;
                pthread_mutex_lock(&S.mu);
                for (i = 0; i < SRV_MAXRES && status == 0; i++)
                    if (c->res[i].used && c->res[i].id == p[0])
                        status = 17;
                if (status == 0) {                      /* the descriptor must be the very object the id was created with (same device + inode), whether or not its creator still exists */
                    for (k = 0; k < g_obj_nreg; k++)
                        if (g_obj_reg[k].id == p[0] && g_obj_reg[k].dev == st.st_dev && g_obj_reg[k].ino == st.st_ino)
                            found = 1;
                    if (!found)
                        status = 71;                    /* EREMOTE: not the creator's object */
                }
                if (status == 0)
                    for (i = 0; i < SRV_MAXRES; i++)
                        if (!c->res[i].used) {
                            c->res[i].used = 1;
                            c->res[i].imported = 1;
                            c->res[i].id = p[0];
                            c->res[i].fd = dup(fd);
                            c->res[i].size = (u64)st.st_size;
                            break;
                        }
                if (status == 0 && i == SRV_MAXRES)
                    status = 12;
                pthread_mutex_unlock(&S.mu);
                close(fd);
                r[0] = status;
                srv_reply(c, cmd, r, 1);
                break;
            }
            case 3: {
                u32 i;

                ok = c->ctx_inited && n == 1 && p[0] != 0;
                pthread_mutex_lock(&S.mu);
                for (i = 0; ok && i < SRV_MAXRES; i++)
                    if (c->res[i].used && c->res[i].id == p[0])
                        srv_retire_ref_locked(&c->res[i]);
                pthread_mutex_unlock(&S.mu);
                break;
            }
            case 0x111: {                               /* Venus SCANOUT_BLOB_EXPORT: 10 words -> [errno, N, handle lo, hi, ...] (25 descriptor words on success) */
                u32 rep[27] = { 0, 25 }, st;

                ok = c->ctx_inited && c->capset_id == 4 && n == 10 && p[0] != 0 &&
                     __atomic_load_n(&S.scanout_support, __ATOMIC_RELAXED);
                if (!ok)
                    break;
                st = (u32)__atomic_exchange_n(&S.blob_export_status, 0, __ATOMIC_SEQ_CST);
                if (st != 0) {
                    rep[0] = st;
                    rep[1] = 0;
                    srv_reply(c, cmd, rep, 2);
                    break;
                }
                rep[2] = 0x7b0000u + p[0];              /* handle lo; hi = generation 1 */
                rep[3] = 1;
                rep[4] = p[1]; rep[5] = p[2]; rep[6] = 0x34325258;
                pthread_mutex_lock(&S.mu);
                srv_scanout_add_locked(c, p[0], rep[2]);
                pthread_mutex_unlock(&S.mu);
                srv_reply(c, cmd, rep, 27);
                break;
            }
            case 0x10C:                                 /* SCANOUT_RELEASE on a Venus connection: a blob image's ticket */
                if (c->capset_id != 4) {
                    ok = srv_virgl_dispatch(c, cmd, p, n);
                    break;
                }
                ok = n == 2 && __atomic_load_n(&S.scanout_support, __ATOMIC_RELAXED);
                if (ok) {
                    u32 st = 0;

                    pthread_mutex_lock(&S.mu);
                    if (p[1] != 1 || !srv_scanout_drop_locked(c, 0, p[0], 0))
                        st = ENOENT;
                    pthread_mutex_unlock(&S.mu);
                    srv_reply(c, cmd, &st, 1);
                }
                break;
            default: {
                const int gm = srv_guest_dispatch(c, cmd, p, n);

                ok = gm >= 0 ? gm : srv_virgl_dispatch(c, cmd, p, n);
                break;
            }
            }
            free(p);
            if (!ok)
                break;
        }
    }
done:
    pthread_mutex_lock(&S.mu);
    c->alive = 0;
    {
        u32 i;

        for (i = 0; i < SRV_MAXWAIT; i++)
            if (c->waits[i].used) {
                if (__atomic_load_n(&S.keepalive, __ATOMIC_RELAXED) && nkeep < 512)
                    keep_fds[nkeep++] = c->waits[i].wfd;
                else
                    close(c->waits[i].wfd);
                c->waits[i].used = 0;
            }
        for (i = 0; i < SRV_MAXRES; i++)
            if (c->res[i].used)
                srv_retire_ref_locked(&c->res[i]);
    }
    close(c->fd);
    c->fd = -1;
    pthread_mutex_unlock(&S.mu);
    return NULL;
}

static void *srv_accept_main(void *unused)
{
    (void)unused;
    for (;;) {
        struct pollfd pf = { S.lfd, POLLIN, 0 };
        int fd, i;

        if (poll(&pf, 1, 50) <= 0) {
            if (__atomic_load_n(&S.closing, __ATOMIC_ACQUIRE))
                break;
            continue;
        }
        if (__atomic_load_n(&S.closing, __ATOMIC_ACQUIRE))
            break;
        fd = accept4(S.lfd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0)
            continue;
        pthread_mutex_lock(&S.mu);
        for (i = 0; i < SRV_MAXCONN; i++) {
            if (!S.conns[i].used)
                break;
            if (!S.conns[i].alive) {                  /* a finished connection: its thread is only returning; reuse the entry */
                pthread_join(S.conns[i].th, NULL);
                S.conns[i].used = 0;
                break;
            }
        }
        if (i == SRV_MAXCONN) {
            pthread_mutex_unlock(&S.mu);
            close(fd);
            continue;
        }
        {
            struct srv_conn *c = &S.conns[i];

            memset(c, 0, sizeof(*c));
            c->used = 1;
            c->fd = fd;
            c->alive = 1;
            c->id = S.nconns++;
            pthread_create(&c->th, NULL, srv_conn_main, c);
        }
        pthread_mutex_unlock(&S.mu);
    }
    return NULL;
}

/* connections are indexed by their id (arrival order) */
static struct srv_conn *srv_conn_by_id(int id)
{
    int i;

    for (i = 0; i < SRV_MAXCONN; i++)
        if (S.conns[i].used && S.conns[i].id == id)
            return &S.conns[i];
    return NULL;
}

static int srv_start(const char *dir)
{
    struct sockaddr_un un = { .sun_family = AF_UNIX };

    snprintf(S.path, sizeof(S.path), "%s/vtest.sock", dir);
    if (strlen(S.path) >= sizeof(un.sun_path))
        return -1;
    memcpy(un.sun_path, S.path, strlen(S.path) + 1);
    unlink(S.path);
    S.lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (S.lfd < 0 || bind(S.lfd, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(S.lfd, 32) != 0)
        return -1;
    __atomic_store_n(&S.closing, 0, __ATOMIC_RELEASE);
    S.running = 1;
    pthread_create(&S.acc, NULL, srv_accept_main, NULL);
    return 0;
}

/* Kill every connection (the server process dies: every descriptor it holds closes), join the threads. */
static void srv_kill_all(void)
{
    int i;

    pthread_mutex_lock(&S.mu);
    for (i = 0; i < SRV_MAXCONN; i++)
        if (S.conns[i].used && S.conns[i].alive && S.conns[i].fd >= 0)
            shutdown(S.conns[i].fd, SHUT_RDWR);
    S.rb_gate = 0;
    S.rb_released = S.rb_arrived;
    pthread_cond_broadcast(&rb_cv);
    pthread_mutex_unlock(&S.mu);
    for (i = 0; i < SRV_MAXCONN; i++)
        if (S.conns[i].used) {
            pthread_join(S.conns[i].th, NULL);
            S.conns[i].used = 0;
        }
    srv_virgl_fini();
}

static void srv_stop(void)
{
    if (!S.running)
        return;
    __atomic_store_n(&S.closing, 1, __ATOMIC_RELEASE);
    pthread_join(S.acc, NULL);
    close(S.lfd);
    S.lfd = -1;
    unlink(S.path);
    S.running = 0;
}

static void srv_free_log(void)
{
    int i;

    pthread_mutex_lock(&S.mu);
    for (i = 0; i < S.nlog; i++)
        free(S.log[i].w);
    S.nlog = 0;
    pthread_mutex_unlock(&S.mu);
}

static void srv_release_keepalive(void)
{
    int i;

    pthread_mutex_lock(&S.mu);
    for (i = 0; i < nkeep; i++)
        close(keep_fds[i]);
    nkeep = 0;
    pthread_mutex_unlock(&S.mu);
}

/* number of logged commands `cmd` on connection `conn` (conn < 0: any) */
static int srv_count(int conn, u32 cmd)
{
    int i, n = 0;

    pthread_mutex_lock(&S.mu);
    for (i = 0; i < S.nlog; i++)
        if (S.log[i].cmd == cmd && (conn < 0 || S.log[i].conn == conn))
            n++;
    pthread_mutex_unlock(&S.mu);
    return n;
}

/* the Nth (0-based) logged command `cmd` of `conn`; returns a pointer into the log (stable: the log is only freed by srv_free_log) or NULL */
static const struct srv_log *srv_nth(int conn, u32 cmd, int nth)
{
    int i;
    const struct srv_log *r = NULL;

    pthread_mutex_lock(&S.mu);
    for (i = 0; i < S.nlog; i++)
        if (S.log[i].cmd == cmd && (conn < 0 || S.log[i].conn == conn) && nth-- == 0) {
            r = &S.log[i];
            break;
        }
    pthread_mutex_unlock(&S.mu);
    return r;
}

/* In the server's global arrival log: an ATTACH_GLOBAL (0x101) comes before the SUBMIT_CMD2 (24) whose first stream word is `marker` (a context's attach must precede the stream that uses the resource). */
static int srv_attach_before_submit(u32 ctx_unused, u32 marker)
{
    int i, att = -1, sub = -1;

    (void)ctx_unused;
    pthread_mutex_lock(&S.mu);
    for (i = 0; i < S.nlog; i++) {
        if (S.log[i].cmd == 0x101 && att < 0)
            att = i;
        if (S.log[i].cmd == 24 && S.log[i].w != NULL && S.log[i].len > 9 && S.log[i].w[9] == marker && sub < 0)
            sub = i;
    }
    pthread_mutex_unlock(&S.mu);
    return att >= 0 && sub >= 0 && att < sub;
}

/* The ATTACH_GLOBAL of resource `res` (0x101, word 0 = the global id) is logged BEFORE the SUBMIT_CMD2 whose first stream word is `marker`: the stream that names a resource must not overtake its attach (R26). */
static int srv_attach_res_before_submit(u32 res, u32 marker)
{
    int i, att = -1, sub = -1;

    pthread_mutex_lock(&S.mu);
    for (i = 0; i < S.nlog; i++) {
        if (S.log[i].cmd == 0x101 && S.log[i].w != NULL && S.log[i].len >= 1 && S.log[i].w[0] == res && att < 0)
            att = i;
        if (S.log[i].cmd == 24 && S.log[i].w != NULL && S.log[i].len > 9 && S.log[i].w[9] == marker && sub < 0)
            sub = i;
    }
    pthread_mutex_unlock(&S.mu);
    return att >= 0 && sub >= 0 && att < sub;
}

static int srv_submit_before_submit(u32 first, u32 second)
{
    int i, a = -1, b = -1;

    pthread_mutex_lock(&S.mu);
    for (i = 0; i < S.nlog; i++) {
        if (S.log[i].cmd != 24 || S.log[i].w == NULL || S.log[i].len <= 9)
            continue;
        if (S.log[i].w[9] == first && a < 0)
            a = i;
        if (S.log[i].w[9] == second && b < 0)
            b = i;
    }
    pthread_mutex_unlock(&S.mu);
    return a >= 0 && b >= 0 && a < b;
}

/* The submit naming this resource must precede the negotiated retirement. */
static int srv_submit_before_unref(u32 marker)
{
    int i, sub = -1, unref = -1;

    pthread_mutex_lock(&S.mu);
    for (i = 0; i < S.nlog; i++) {
        if (S.log[i].cmd == 24 && S.log[i].w != NULL && S.log[i].len > 9 && S.log[i].w[9] == marker && sub < 0)
            sub = i;
        if (S.log[i].cmd == 0x110 && unref < 0)
            unref = i;
    }
    pthread_mutex_unlock(&S.mu);
    return sub >= 0 && unref >= 0 && sub < unref;
}

static int srv_alive_conns(void)
{
    int i, n = 0;

    pthread_mutex_lock(&S.mu);
    for (i = 0; i < SRV_MAXCONN; i++)
        if (S.conns[i].used && S.conns[i].alive)
            n++;
    pthread_mutex_unlock(&S.mu);
    return n;
}

static int srv_total_conns(void)
{
    int n;

    pthread_mutex_lock(&S.mu);
    n = S.nconns;
    pthread_mutex_unlock(&S.mu);
    return n;
}

static void srv_signal(int conn, u32 sync, u64 value)
{
    struct srv_conn *c;

    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(conn);
    if (c != NULL && c->alive && sync >= 1 && sync < SRV_MAXSYNC) {
        if (value > c->syncv[sync]) {
            srv_virgl_finish_draw_locked(c);
            c->syncv[sync] = value;
        }
        srv_check_waits(c);
    }
    pthread_mutex_unlock(&S.mu);
}

static void srv_kill_conn(int conn)
{
    struct srv_conn *c;

    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(conn);
    if (c != NULL && c->alive && c->fd >= 0)
        shutdown(c->fd, SHUT_RDWR);
    pthread_mutex_unlock(&S.mu);
}

/* The server drops the connection that sent the next logged `cmd` `ms` later (EOF to a client stuck waiting for the reply). */
struct srv_kill_arg { u32 cmd; int ms, have; };
static void *srv_kill_later_main(void *p)
{
    struct srv_kill_arg a = *(struct srv_kill_arg *)p;
    const struct srv_log *l;
    int i;

    free(p);
    for (i = 0; i < 5000 && srv_count(-1, a.cmd) <= a.have; i++)
        usleep(1000);
    usleep((useconds_t)a.ms * 1000);
    l = srv_nth(-1, a.cmd, a.have);
    if (l != NULL)
        srv_kill_conn(l->conn);
    return NULL;
}
static void srv_kill_later(u32 cmd, int ms)
{
    struct srv_kill_arg *a = malloc(sizeof(*a));
    pthread_t th;

    a->cmd = cmd;
    a->ms = ms;
    a->have = srv_count(-1, cmd);
    pthread_create(&th, NULL, srv_kill_later_main, a);
    pthread_detach(th);
}

static int srv_pending_waits(int conn)
{
    struct srv_conn *c;
    int i, n = 0;

    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(conn);
    for (i = 0; c != NULL && i < SRV_MAXWAIT; i++)
        n += c->waits[i].used;
    pthread_mutex_unlock(&S.mu);
    return n;
}

/* read back a blob's first byte at `off` through the server's own descriptor (what the server sees) */
static int srv_blob_pread(int conn, u32 res, u64 off, void *buf, size_t n)
{
    struct srv_conn *c;
    int i, r = -1;

    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(conn);
    for (i = 0; c != NULL && i < SRV_MAXRES; i++)
        if (c->res[i].used && c->res[i].id == res)
            r = (int)pread(c->res[i].fd, buf, n, (off_t)off);
    pthread_mutex_unlock(&S.mu);
    return r;
}

static int srv_live_res(int conn)
{
    struct srv_conn *c;
    int i, n = 0;

    pthread_mutex_lock(&S.mu);
    c = srv_conn_by_id(conn);
    for (i = 0; c != NULL && i < SRV_MAXRES; i++)
        n += c->res[i].used;
    pthread_mutex_unlock(&S.mu);
    return n;
}

static int fd_count(void)
{
    DIR *d = opendir("/proc/self/fd");
    struct dirent *e;
    int n = 0;

    while (d != NULL && (e = readdir(d)) != NULL)
        if (e->d_name[0] != '.')
            n++;
    if (d != NULL)
        closedir(d);
    return n - 1;                                     /* the DIR's own descriptor */
}

