#ifndef LKL_CONSOLE_SERVER_H
#define LKL_CONSOLE_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

struct lkl_console_server;

enum lkl_console_action {
    LKL_CONSOLE_DESKTOP_START = 1,
    LKL_CONSOLE_DESKTOP_STOP,
    LKL_CONSOLE_LINUX_STOP,
};

typedef int (*lkl_console_action_fn)(void *opaque,
    enum lkl_console_action action);
struct lkl_console_server_config {
    const char *bind_policy; /* loopback, lan, or an IPv4 address */
    const char *token;
    const char *boot_id;     /* stable for one core boot */
    uint16_t port;
    uint32_t ring_kib;       /* zero selects 1024 */
    uint32_t max_viewers;    /* zero selects 4 */
    uint32_t viewer_queue_kib; /* zero selects 256 */
    uint32_t slow_seconds;   /* zero selects 30 */
    uint16_t default_cols;   /* zero selects 120 */
    uint16_t default_rows;   /* zero selects 40 */
    bool one_shot;           /* detach sends guest EOF */
    lkl_console_action_fn request_action; /* optional authenticated controls */
    void *request_action_opaque;
    bool external_logs;      /* caller owns LOG_READ and calls append_log */
    FILE *trace;
};

struct lkl_console_server_stats {
    uint64_t input_bytes;
    uint64_t output_bytes;
    uint64_t ring_start;
    uint64_t ring_end;
    uint32_t authenticated_websockets;
    uint8_t output_sha256[32];
    uint32_t dropped_slow_viewers;
    uint32_t refused_viewers;
    int error;
};

/* Owns typed CONSOLE and LOG_READ relays. Browser keys feed the real tty
 * (WRITE_IN|TTY); geometry uses WINSIZE alone, never bytes in stdin.
 * stop drains stdout/stderr and flushes viewer output before closing; bounded
 * drain/flush failures are reported in stats.error. HUP closes SPAWN stdin. */
int lkl_console_server_start_native(const struct lkl_console_server_config *,
    int ctl_number, struct lkl_console_server **);
void lkl_console_server_append_log(struct lkl_console_server *, const void *, size_t);
void lkl_console_server_stop(struct lkl_console_server *server,
    struct lkl_console_server_stats *stats);

#endif
