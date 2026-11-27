#ifndef __FreeBSD__
#define _GNU_SOURCE
#endif
/* UNIT harness only: real HTTP/WebSocket server and sockets, with a typed core
 * syscall double. The echo/flood protocol and action callbacks are test inputs,
 * not a shipping guest backend or a native VM qualification receipt. */
#include "lkl_console_server.h"
#include "lkl_core_abi.h"
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TEST_CTL 987
#define QUEUE_BYTES 65536U
struct queue { unsigned char bytes[QUEUE_BYTES]; size_t head, used; };
static struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    struct queue input, output;
    bool stopping, finished, input_hup, log_sent, boot_ready;
    unsigned stdout_reads, cols, rows, resizes, hups;
    uint64_t flood_bytes;
    atomic_uint actions[4];
} kernel = { .lock = PTHREAD_MUTEX_INITIALIZER,
    .changed = PTHREAD_COND_INITIALIZER };

/* All queue operations run under kernel.lock. */
static size_t put(struct queue *q, const void *data, size_t length)
{
    const unsigned char *bytes = data;
    size_t amount = length < QUEUE_BYTES - q->used ? length : QUEUE_BYTES - q->used;
    size_t start = (q->head + q->used) % QUEUE_BYTES;
    size_t first = amount < QUEUE_BYTES - start ? amount : QUEUE_BYTES - start;
    if (amount) {
        memcpy(q->bytes + start, bytes, first);
        memcpy(q->bytes, bytes + first, amount - first);
    }
    q->used += amount;
    if (amount) pthread_cond_broadcast(&kernel.changed);
    return amount;
}
static size_t take(struct queue *q, void *data, size_t length)
{
    unsigned char *bytes = data;
    size_t amount = length < q->used ? length : q->used;
    size_t first = amount < QUEUE_BYTES - q->head ? amount : QUEUE_BYTES - q->head;
    if (amount) {
        memcpy(bytes, q->bytes + q->head, first);
        memcpy(bytes + first, q->bytes, amount - first);
    }
    q->head = (q->head + amount) % QUEUE_BYTES;
    q->used -= amount;
    if (amount) pthread_cond_broadcast(&kernel.changed);
    return amount;
}
static int output(const void *data, size_t length)
{
    const unsigned char *bytes = data;
    pthread_mutex_lock(&kernel.lock);
    while (length && !kernel.stopping) {
        size_t amount = put(&kernel.output, bytes, length);
        bytes += amount;
        length -= amount;
        if (length && pthread_cond_wait(&kernel.changed, &kernel.lock) != 0) {
            pthread_mutex_unlock(&kernel.lock);
            return EIO;
        }
    }
    pthread_mutex_unlock(&kernel.lock);
    return length ? ECANCELED : 0;
}
static int deadline(struct timespec *when, unsigned milliseconds)
{
    if (clock_gettime(CLOCK_REALTIME, when) != 0)
        return errno;
    when->tv_sec += milliseconds / 1000;
    when->tv_nsec += (long)(milliseconds % 1000) * 1000000L;
    if (when->tv_nsec >= 1000000000L) {
        when->tv_sec++;
        when->tv_nsec -= 1000000000L;
    }
    return 0;
}

long syscall(long number, ...)
{
    va_list ap;
    va_start(ap, number);
    unsigned op = va_arg(ap, unsigned);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (number != TEST_CTL || arg == NULL) { errno = EINVAL; return -1; }
    int error = 0;
    pthread_mutex_lock(&kernel.lock);
    if (op == LKL_CTL_LOG_READ) {
        struct lkl_ctl_log_read_args *a = arg;
        static const char log[] = "kernel-before-viewer\n";
        a->out_len = a->out_lost_bytes = 0;
        if (kernel.log_sent) {
            /* The second call follows ring_append of the preceding log read. */
            if (!kernel.boot_ready) {
                kernel.boot_ready = true;
                pthread_cond_broadcast(&kernel.changed);
            }
        } else if (kernel.stdout_reads >= 2) {
            /* A second stdout read proves its first ring_append completed. */
            if (a->buf_len < sizeof(log) - 1) error = EINVAL;
            else {
                memcpy(a->buf, log, sizeof(log) - 1);
                a->out_len = sizeof(log) - 1;
                a->cursor = sizeof(log) - 1;
                kernel.log_sent = true;
            }
        }
    } else if (op == LKL_CTL_CONSOLE) {
        struct lkl_ctl_console_args *a = arg;
        a->out_len = 0;
        if (a->flags == LKL_CONSOLE_WINSIZE) {
            if (a->buf != NULL || a->buf_len != 0) error = EINVAL;
            else { kernel.cols = a->ws_cols; kernel.rows = a->ws_rows; kernel.resizes++; }
        } else if (a->flags == (LKL_CONSOLE_WRITE_IN | LKL_CONSOLE_TTY)) {
            /* No LKW control packet is ever accepted as guest stdin. */
            const unsigned char *bytes = a->buf;
            if (a->buf_len >= 4 && bytes[0] == 0xff && !memcmp(bytes + 1, "LKW", 3))
                error = EPROTO;
            else {
                a->out_len = (lkl_u32)put(&kernel.input, a->buf, a->buf_len);
                if (a->buf_len && !a->out_len) error = EAGAIN;
            }
        } else if (a->flags == LKL_CONSOLE_HUP_IN) {
            kernel.input_hup = true;
            kernel.hups++;
            pthread_cond_broadcast(&kernel.changed);
        } else if (a->flags == LKL_CONSOLE_READ_OUT) {
            kernel.stdout_reads++;
            if (!kernel.output.used && a->timeout_ms && !kernel.stopping) {
                struct timespec until;
                error = deadline(&until, a->timeout_ms);
                while (!error && !kernel.output.used && !kernel.stopping) {
                    error = pthread_cond_timedwait(&kernel.changed, &kernel.lock, &until);
                    if (error == ETIMEDOUT) { error = 0; break; }
                }
            }
            if (!error) a->out_len = (lkl_u32)take(&kernel.output, a->buf, a->buf_len);
        } else if (a->flags != LKL_CONSOLE_READ_ERR) error = EINVAL;
    } else error = ENOSYS;
    pthread_mutex_unlock(&kernel.lock);
    if (error) { errno = error; return -1; }
    return 0;
}

static void *guest(void *unused)
{
    (void)unused;
    char line[4096];
    size_t used = 0;
    unsigned char flood[1024];
    memset(flood, 'F', sizeof(flood));
    for (;;) {
        unsigned char byte;
        pthread_mutex_lock(&kernel.lock);
        while (!kernel.input.used && !kernel.stopping && !kernel.input_hup)
            pthread_cond_wait(&kernel.changed, &kernel.lock);
        bool done = kernel.stopping || (!kernel.input.used && kernel.input_hup);
        if (!done) take(&kernel.input, &byte, 1);
        pthread_mutex_unlock(&kernel.lock);
        if (done) break;
        if (used == sizeof(line) - 1) break;
        line[used++] = (char)byte;
        if (byte != '\n') continue;
        line[used] = '\0';
        if (!strcmp(line, "STOP\n")) {
            (void)output("session-stopped\n", 16);
            break;
        }
        if (!strcmp(line, "FLOOD\n")) {
            for (unsigned n = 0; n < 2048; n++) {
                if (output(flood, sizeof(flood)) != 0) break;
                kernel.flood_bytes += sizeof(flood);
                usleep(5000);
            }
            if (output("\nflood-complete\n", 16) != 0) break;
        } else if (output("echo:", 5) != 0 || output(line, used) != 0) break;
        used = 0;
    }
    pthread_mutex_lock(&kernel.lock);
    kernel.finished = true;
    pthread_cond_broadcast(&kernel.changed);
    pthread_mutex_unlock(&kernel.lock);
    return NULL;
}
static int action(void *unused, enum lkl_console_action request)
{
    (void)unused;
    if (request < LKL_CONSOLE_DESKTOP_START || request > LKL_CONSOLE_LINUX_STOP)
        return EINVAL;
    atomic_fetch_add_explicit(&kernel.actions[request], 1, memory_order_relaxed);
    return 0;
}
static unsigned parse(const char *text, unsigned maximum)
{
    char *end;
    errno = 0;
    unsigned long value = strtoul(text, &end, 10);
    if (errno || !*text || *text == '-' || *end || !value || value > maximum)
        return 0;
    return (unsigned)value;
}
int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "UNIT usage: %s PORT TOKEN SLOW_SECONDS\n", argv[0]);
        return 2;
    }
    unsigned port = parse(argv[1], 65535), slow = parse(argv[3], 300);
    if (!port || !slow) return 2;
    for (unsigned n = 0; n < 4; n++) atomic_init(&kernel.actions[n], 0);
    static const char boot[] = "guest-before-viewer\n";
    pthread_mutex_lock(&kernel.lock);
    put(&kernel.output, boot, sizeof(boot) - 1);
    pthread_mutex_unlock(&kernel.lock);
    struct lkl_console_server_config config = {
        .bind_policy = "loopback", .token = argv[2], .boot_id = "stage0-session",
        .port = (uint16_t)port, .ring_kib = 1024, .max_viewers = 4,
        .viewer_queue_kib = 256, .slow_seconds = slow, .request_action = action,
        .trace = stderr
    };
    struct lkl_console_server *server = NULL;
    struct lkl_console_server_stats stats = {0};
    int error = lkl_console_server_start_native(&config, TEST_CTL, &server);
    if (error) { fprintf(stderr, "UNIT start error=%d\n", error); return 1; }
    pthread_t thread;
    error = pthread_create(&thread, NULL, guest, NULL);
    bool started = error == 0;
    pthread_mutex_lock(&kernel.lock);
    struct timespec until;
    if (!error) error = deadline(&until, 5000);
    while (!error && !kernel.boot_ready)
        error = pthread_cond_timedwait(&kernel.changed, &kernel.lock, &until);
    if (!error) {
        fprintf(stderr, "UNIT_NATIVE_CONSOLE_READY\n");
        fflush(stderr);
        error = deadline(&until, 120000);
    }
    while (!error && !kernel.finished)
        error = pthread_cond_timedwait(&kernel.changed, &kernel.lock, &until);
    kernel.stopping = true;
    pthread_cond_broadcast(&kernel.changed);
    pthread_mutex_unlock(&kernel.lock);
    if (started) {
        int joined = pthread_join(thread, NULL);
        if (!error) error = joined;
    }
    lkl_console_server_stop(server, &stats);
    unsigned actions[4];
    for (unsigned n = 0; n < 4; n++) actions[n] = atomic_load_explicit(&kernel.actions[n], memory_order_relaxed);
    bool ok = !error && !stats.error && stats.authenticated_websockets >= 5 &&
        stats.dropped_slow_viewers > 0 && stats.refused_viewers > 0 &&
        actions[1] == 1 && actions[2] == 1 && actions[3] == 1 &&
        kernel.cols == 100 && kernel.rows == 30 && kernel.resizes >= 3 &&
        kernel.hups == 1 && kernel.flood_bytes == 2048U * 1024U &&
        stats.input_bytes > 0 && stats.output_bytes > kernel.flood_bytes;
    printf("{\"test\":\"native_console_sessions_host\",\"scope\":\"unit\","
        "\"errno\":%d,\"relay_errno\":%d,\"websockets\":%u,\"dropped\":%u,"
        "\"refused\":%u,\"cols\":%u,\"rows\":%u,\"resizes\":%u,\"hups\":%u,"
        "\"actions\":[%u,%u,%u],\"flood_bytes\":%" PRIu64 ",\"ok\":%s}\n",
        error, stats.error, stats.authenticated_websockets, stats.dropped_slow_viewers,
        stats.refused_viewers, kernel.cols, kernel.rows, kernel.resizes, kernel.hups,
        actions[1], actions[2], actions[3], kernel.flood_bytes, ok ? "true" : "false");
    return ok ? 0 : 1;
}
