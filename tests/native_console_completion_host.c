/* Exercise real controller, RFB and native relay completion paths with the
 * kernel syscall, clock and drain output sink controlled by the test.
 * Not a native qualification run. */
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>
#include "lkl_core_abi.h"

static uint64_t fake_ms;
static unsigned calls, writes, hups, read_out, read_err, offset;
static int mode, tty_expected, browser_input;
static uint64_t collected_bytes;
static const char *payload = "abcdef";
enum { PARTIAL, ZERO, AGAIN, FAIL, OVERSIZE, HUP_FAIL, EMPTY,
       BACKPRESSURE, BLOCKED, DRAIN_FAIL, DRAIN_LATE_FAIL, DRAIN_FOREVER,
       IDLE, SLOW_SPAWN, READ_FAIL, FIRST_ZERO, RESIZE, RESIZE_FAIL, DRAIN_ONCE };

static int fake_clock_gettime(clockid_t clock, struct timespec *t)
{
    assert(clock == CLOCK_MONOTONIC);
    t->tv_sec = (time_t)(fake_ms / 1000);
    t->tv_nsec = (long)(fake_ms % 1000) * 1000000L;
    return 0;
}
static int fake_nanosleep(const struct timespec *t, struct timespec *left)
{
    (void)left;
    assert(t->tv_sec == 0 && t->tv_nsec > 0 && t->tv_nsec <= 20000000L);
    fake_ms += (uint64_t)t->tv_nsec / 1000000;
    return 0;
}
static int fake_usleep(useconds_t us)
{
    fake_ms += us / 1000;
    return 0;
}
static long fake_syscall(long number, ...)
{
    va_list ap;
    assert(number == 987);
    va_start(ap, number);
    unsigned op = va_arg(ap, unsigned);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    calls++;
    if (op == LKL_CTL_SPAWN) {
        struct lkl_ctl_spawn_args *a = arg;
        a->out_pid = 7;
        if (mode == SLOW_SPAWN) fake_ms += 1001;
        return 0;
    }
    assert(op == LKL_CTL_CONSOLE);
    struct lkl_ctl_console_args *a = arg;
    if (a->flags == LKL_CONSOLE_WINSIZE) {
        assert(mode == RESIZE || mode == RESIZE_FAIL);
        assert(a->buf == NULL && a->buf_len == 0);
        assert(a->ws_rows == 37 && a->ws_cols == 111);
        assert(a->ws_xpixel == 0 && a->ws_ypixel == 0);
        if (mode == RESIZE_FAIL) { errno = EIO; return -1; }
        return 0;
    }
    if (a->flags & LKL_CONSOLE_WRITE_IN) {
        assert(!(a->flags & LKL_CONSOLE_HUP_IN));
        assert(!!(a->flags & LKL_CONSOLE_TTY) == tty_expected);
        assert(browser_input ? a->timeout_ms > 0 && a->timeout_ms <= 250 : a->timeout_ms == 0);
        assert(a->buf_len == strlen(payload) - offset || mode == EMPTY);
        assert(mode == EMPTY || !memcmp(a->buf, payload + offset, a->buf_len));
        writes++;
        if (mode == FIRST_ZERO) a->out_len = 0;
        else if (writes == 1 && mode != EMPTY) a->out_len = 2;
        else if (mode == ZERO || (mode == BACKPRESSURE && writes == 3)) a->out_len = 0;
        else if (mode == AGAIN || mode == BLOCKED || (mode == BACKPRESSURE && writes == 2)) {
            errno = EAGAIN; return -1;
        } else if (mode == FAIL) { errno = EIO; return -1; }
        else if (mode == OVERSIZE) a->out_len = a->buf_len + 1;
        else a->out_len = a->buf_len;
        if (a->out_len <= a->buf_len) offset += a->out_len;
        return 0;
    }
    if (a->flags == LKL_CONSOLE_HUP_IN) {
        assert(offset == strlen(payload) || mode == EMPTY);
        assert(a->buf == NULL && a->buf_len == 0);
        hups++;
        if (mode == HUP_FAIL) { errno = EIO; return -1; }
        return 0;
    }
    if (a->flags == LKL_CONSOLE_READ_OUT) {
        read_out++;
        if (mode == READ_FAIL) { errno = EIO; return -1; }
        fake_ms += a->timeout_ms;
        a->out_len = 0;
        if (mode == DRAIN_ONCE && read_out == 1) {
            memcpy(a->buf, "last-out", 8); a->out_len = 8;
        }
        return 0;
    }
    assert(a->flags == LKL_CONSOLE_READ_ERR && a->timeout_ms == 0);
    read_err++;
    if (mode == DRAIN_FAIL || (mode == DRAIN_LATE_FAIL && read_err == 2)) {
        errno = EIO; return -1;
    }
    if (mode == DRAIN_LATE_FAIL || mode == DRAIN_FOREVER) {
        memset(a->buf, 'x', a->buf_len);
        a->out_len = a->buf_len;
        fake_ms++;
    } else if (mode == DRAIN_ONCE && read_err == 1) {
        memcpy(a->buf, "last-err", 8); a->out_len = 8;
    } else a->out_len = 0;
    return 0;
}

#define syscall fake_syscall
#define clock_gettime fake_clock_gettime
#define nanosleep fake_nanosleep
#define usleep fake_usleep
#include "../host/freebsd/display_rfb.c"
#undef syscall
#undef clock_gettime
#undef nanosleep
#undef usleep

static void usage(void) { abort(); }
static int control(unsigned op, void *a, const char *name)
{
    (void)name;
    return fake_syscall(987, op, a) == -1;
}
/* Generated verbatim from the retained relay and CLI by the Python driver. */
struct lkl_console_server {
    pthread_mutex_t input_lock, lock;
    int ctl_number;
    uint16_t cols, rows;
    FILE *trace;
    atomic_bool stopping;
    unsigned slow_seconds;
};
static void ring_append(struct lkl_console_server *server,
    const unsigned char *bytes, size_t length)
{
    (void)server; (void)bytes;
    collected_bytes += length;
}
#define SHUTDOWN_WAIT_MS 2000U
#define clock_gettime fake_clock_gettime
#define usleep fake_usleep
#define syscall fake_syscall
#include "console_resize.inc"
#undef syscall
#undef usleep
#undef clock_gettime
#include "console_transfer.inc"

static void reset(int m)
{
    fake_ms = calls = writes = hups = read_out = read_err = offset = 0;
    tty_expected = browser_input = 0;
    collected_bytes = 0;
    payload = "abcdef";
    mode = m;
    ctl_fd_number = 987;
}
static void relay_cases(void)
{
    struct lkl_console_server server = { .ctl_number = 987, .slow_seconds = 1 };
    atomic_init(&server.stopping, false);
    assert(pthread_mutex_init(&server.input_lock, NULL) == 0);
    reset(BACKPRESSURE);
    browser_input = tty_expected = 1;
    assert(console_send_input(&server, (const unsigned char *)payload, strlen(payload)) == 0);
    assert(offset == 6 && writes == 4 && hups == 0 && fake_ms == 2);
    reset(BLOCKED);
    browser_input = tty_expected = 1;
    assert(console_send_input(&server, (const unsigned char *)payload, strlen(payload)) == ETIMEDOUT);
    assert(offset == 2 && fake_ms == 1000 && hups == 0);
    reset(DRAIN_ONCE);
    assert(drain_console(&server) == 0 && collected_bytes == 16 && read_out == 2 && read_err == 2);
    reset(DRAIN_FAIL);
    assert(drain_console(&server) == EIO && collected_bytes == 0);
    reset(DRAIN_LATE_FAIL);
    assert(drain_console(&server) == EIO && collected_bytes == 4096 && read_err == 2);
    reset(DRAIN_FOREVER);
    assert(drain_console(&server) == ETIMEDOUT && fake_ms == SHUTDOWN_WAIT_MS);
    assert(pthread_mutex_destroy(&server.input_lock) == 0);
    puts("{\"test\":\"native_relay_drain\",\"ok\":true}");
}

static void resize_cases(void)
{
    struct lkl_console_server server = { .ctl_number = 987 };
    assert(pthread_mutex_init(&server.lock, NULL) == 0);
    assert(pthread_mutex_init(&server.input_lock, NULL) == 0);
    reset(RESIZE);
    const unsigned char message[] = "{\"type\":\"resize\",\"cols\":111,\"rows\":37}";
    assert(parse_resize(&server, message, sizeof(message) - 1) == 0);
    assert(calls == 1 && writes == 0 && server.cols == 111 && server.rows == 37);
    reset(RESIZE_FAIL);
    server.cols = server.rows = 0;
    assert(parse_resize(&server, message, sizeof(message) - 1) == EIO);
    assert(calls == 1 && writes == 0 && server.cols == 0 && server.rows == 0);
    assert(console_send_resize(&server, 0, 37) == EINVAL && calls == 1);
    assert(parse_resize(&server, message, sizeof(message) - 2) == EPROTO && calls == 1);
    assert(pthread_mutex_destroy(&server.lock) == 0);
    assert(pthread_mutex_destroy(&server.input_lock) == 0);
    puts("{\"test\":\"browser_resize\",\"ok\":true}");
}

static void rfb_cases(void)
{
    struct guest_state g = {0};
    struct line_buffer lines = {0};
    reset(BACKPRESSURE);
    assert(console_write_line(payload, 50) == 0);
    assert(offset == 6 && writes == 4 && fake_ms == 10);
    /* A 5 ms polling slice must not discard a partially written event when
     * backpressure lasts 10 ms but the enclosing deadline has time left. */
    struct display_rfb_server server = {0};
    assert(pthread_mutex_init(&server.mutex, NULL) == 0);
    server.queued_input[0] = (struct lx_input_event){ .type = 1, .code = 2, .value = 3 };
    server.queued_input_count = 1;
    reset(BACKPRESSURE);
    payload = "ev 1 2 3\n";
    g.input_ready = 1;
    assert(wait_for(&g, &lines, &server, pred_done, 5, 50, "input slice") == ETIMEDOUT);
    assert(offset == strlen(payload) && fake_ms == 15 && writes == 4);
    assert(server.queued_input_count == 0);
    assert(pthread_mutex_destroy(&server.mutex) == 0);
    g.input_ready = 0;
    reset(BLOCKED);
    assert(console_write_line(payload, 7) == ETIMEDOUT);
    assert(offset == 2 && fake_ms == 7 && writes == 3);
    reset(ZERO);
    assert(console_write_line(payload, 7) == ETIMEDOUT);
    assert(offset == 2 && fake_ms == 7);
    reset(FAIL);
    assert(console_write_line(payload, 50) == EIO && offset == 2);
    reset(OVERSIZE);
    assert(console_write_line(payload, 50) == EPROTO && offset == 2);
    reset(PARTIAL);
    assert(console_write_line(payload, 0) == ETIMEDOUT && calls == 0);
    reset(DRAIN_FAIL);
    assert(pump_console(&g, &lines, 0, 50) == EIO && read_err == 1);
    reset(DRAIN_LATE_FAIL);
    assert(pump_console(&g, &lines, 0, 50) == EIO && read_err == 2);
    reset(READ_FAIL);
    assert(pump_console(&g, &lines, 0, 50) == EIO && read_err == 0);
    reset(DRAIN_FOREVER);
    assert(pump_console(&g, &lines, 0, 7) == ETIMEDOUT && fake_ms == 7);
    reset(IDLE);
    assert(wait_for(&g, &lines, NULL, pred_done, 60000, 7, "global cap") == ETIMEDOUT);
    assert(fake_ms == 7 && read_out == 1);
    reset(IDLE);
    assert(wait_for(&g, &lines, NULL, pred_done, 5, 50, "phase cap") == ETIMEDOUT);
    assert(fake_ms == 5);
    assert(wait_for(&g, &lines, NULL, pred_done, 50, 7, "shared cap") == ETIMEDOUT);
    assert(fake_ms == 7);
    reset(IDLE);
    g.done = 1;
    assert(wait_for(&g, &lines, NULL, pred_done, 50, 0, "expired") == ETIMEDOUT);
    assert(calls == 0); /* Even a ready predicate cannot make an expired run pass. */
    free(lines.data);
    puts("{\"test\":\"rfb_completion\",\"ok\":true}");
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "relay-cases")) { relay_cases(); return 0; }
    if (!strcmp(argv[1], "resize-cases")) { resize_cases(); return 0; }
    if (!strcmp(argv[1], "winsize") || !strcmp(argv[1], "winsize-error")) {
        int fails = !strcmp(argv[1], "winsize-error");
        reset(fails ? RESIZE_FAIL : RESIZE);
        char *args[] = {"winsize", "37", "111"};
        assert(console_transfer(3, args) == fails);
        assert(calls == 1 && writes == 0 && hups == 0);
        return 0;
    }
    if (!strcmp(argv[1], "rfb-cases")) { rfb_cases(); return 0; }
    if (!strncmp(argv[1], "deadline-", 9)) {
        char *args[] = {"--port", "5901", "--timeout", argv[1] + 9};
        reset(IDLE);
        assert(lklctl_rfb(987, 4, args) == 1);
        assert(fake_ms == strtoul(argv[1] + 9, NULL, 10) * 1000);
        return 0;
    }
    if (!strcmp(argv[1], "spawn-deadline")) {
        char *args[] = {"--port", "5901", "--timeout", "1"};
        reset(SLOW_SPAWN);
        assert(lklctl_rfb(987, 4, args) == 1 && calls == 1);
        return 0;
    }
    int expected = 1;
    if (!strcmp(argv[1], "partial")) { reset(PARTIAL); expected = 0; }
    else if (!strcmp(argv[1], "tty")) { reset(PARTIAL); tty_expected = 1; expected = 0; }
    else if (!strcmp(argv[1], "empty")) { reset(EMPTY); expected = 0; }
    else if (!strcmp(argv[1], "zero")) reset(ZERO);
    else if (!strcmp(argv[1], "first-zero")) reset(FIRST_ZERO);
    else if (!strcmp(argv[1], "again")) reset(AGAIN);
    else if (!strcmp(argv[1], "error")) reset(FAIL);
    else if (!strcmp(argv[1], "oversize")) reset(OVERSIZE);
    else if (!strcmp(argv[1], "hup-error")) reset(HUP_FAIL);
    else abort();
    char *args[] = {"write-in", mode == EMPTY ? "" : (char *)payload, tty_expected ? "--tty" : "--hup"};
    assert(console_transfer(3, args) == expected);
    assert(hups == (mode == PARTIAL ? !tty_expected : mode == EMPTY || mode == HUP_FAIL));
    assert(writes == (mode == EMPTY || mode == FIRST_ZERO ? 1 : 2));
    return 0;
}
