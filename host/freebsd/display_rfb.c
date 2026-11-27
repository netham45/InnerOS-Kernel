/* Native controller RFB presenter.
 *
 * Pixels are copied through FRAME_READ. Input is sent as "ev TYPE CODE VALUE"
 * lines through CONSOLE to desktop_guest, which owns Linux uinput.
 * The DRM frame readback, evdev input, exact ALSA loopback PCM, page-flip,
 * distinct-frame/update and key/pointer assertions below remain authoritative.
 * RFB None security is restricted to 127.0.0.1.
 */
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lkl_core_abi.h"
#include "display_presenter.h"
#include "display.h"
#include "display_rfb.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define RFB_RAW 0
#define RFB_HEXTILE 5
#define RFB_MAX_DIMENSION LKL_DISPLAY_MAX_DIMENSION
#define LX_EV_SYN 0U
#define LX_EV_KEY 1U
#define LX_EV_REL 2U
#define LX_EV_ABS 3U
#define LX_SYN_REPORT 0U
#define LX_REL_X 0U
#define LX_REL_Y 1U
#define LX_ABS_X 0U
#define LX_ABS_Y 1U
#define LX_BTN_LEFT 272U
#define LX_BTN_RIGHT 273U
#define LX_BTN_MIDDLE 274U

/* struct input_event on the wire between this file and desktop_guest (x86-64 Linux layout is not needed: only the three fields
 * travel, as text). */
struct lx_input_event {
    uint16_t type, code;
    int32_t value;
};

struct display_rfb_stats {
    uint64_t frame_counter;
    uint64_t update_counter;
    uint64_t raw_rectangles;
    uint64_t hextile_rectangles;
    uint64_t key_events;
    uint64_t pointer_events;
};

struct display_rfb_server {
    int listener;
    int wake[2];
    pthread_t thread;
    pthread_mutex_t mutex;
    atomic_int stopping;
    atomic_int client_fd;
    uint32_t width, height, stride;
    uint32_t pointer_x, pointer_y;
    uint8_t pointer_buttons;
    uint8_t *current;
    uint8_t *previous;
    uint8_t *wire;
    size_t frame_bytes;
    int force_full, damage_pending, observed_valid;
    uint64_t observed_hash;
    uint32_t damage_x1, damage_y1, damage_x2, damage_y2;
    struct lx_input_event queued_input[256];
    size_t queued_input_count;
    char name[64];
    struct display_rfb_stats stats;
    /* FRAME_READ source */
    int ctl_number;
    uint32_t scanout_id;
    uint64_t frame_seq;
};

struct rfb_client {
    int descriptor;
    int raw;
    int hextile;
    int has_frame;
};

/* ---- display_rfb.c protocol code, verbatim ---- */
static uint16_t
load_be16(const unsigned char *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] << 8 | bytes[1]);
}

static uint32_t
load_be32(const unsigned char *bytes)
{
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 |
        (uint32_t)bytes[2] << 8 | bytes[3];
}

static void
store_be16(unsigned char *bytes, uint16_t value)
{
    bytes[0] = (unsigned char)(value >> 8);
    bytes[1] = (unsigned char)value;
}

static void
store_be32(unsigned char *bytes, uint32_t value)
{
    bytes[0] = (unsigned char)(value >> 24);
    bytes[1] = (unsigned char)(value >> 16);
    bytes[2] = (unsigned char)(value >> 8);
    bytes[3] = (unsigned char)value;
}

static int
write_socket(int descriptor, const void *data, size_t length)
{
    const unsigned char *bytes = data;

    while (length != 0) {
        ssize_t written = send(descriptor, bytes, length, MSG_NOSIGNAL);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return written < 0 ? errno : EPIPE;
        bytes += (size_t)written;
        length -= (size_t)written;
    }
    return 0;
}

static void
drain_wake(struct display_rfb_server *server)
{
    unsigned char bytes[64];

    while (read(server->wake[0], bytes, sizeof(bytes)) > 0)
        ;
}

static void
wake_server(struct display_rfb_server *server)
{
    unsigned char byte = 1;

    if (write(server->wake[1], &byte, 1) < 0 && errno != EAGAIN &&
        errno != EWOULDBLOCK)
        atomic_store_explicit(&server->stopping, 1, memory_order_release);
}

static int
read_socket(struct display_rfb_server *server, int descriptor, void *data,
    size_t length)
{
    unsigned char *bytes = data;

    while (length != 0) {
        struct pollfd pollfds[2] = {
            { .fd = descriptor, .events = POLLIN },
            { .fd = server->wake[0], .events = POLLIN },
        };
        int result;

        do {
            result = poll(pollfds, 2, -1);
        } while (result < 0 && errno == EINTR);
        if (result < 0)
            return errno;
        if (pollfds[1].revents & POLLIN) {
            drain_wake(server);
            if (atomic_load_explicit(&server->stopping, memory_order_acquire))
                return ECANCELED;
        }
        if (pollfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
            return ECONNRESET;
        if (pollfds[0].revents & POLLIN) {
            ssize_t received = recv(descriptor, bytes, length, 0);
            if (received < 0 && errno == EINTR)
                continue;
            if (received <= 0)
                return received < 0 ? errno : ECONNRESET;
            bytes += (size_t)received;
            length -= (size_t)received;
        }
    }
    return 0;
}

static uint16_t
keysym_to_key(uint32_t keysym)
{
    static const uint16_t letters[26] = {
        30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
        49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,
    };
    static const uint16_t digits[10] = { 11, 2, 3, 4, 5, 6, 7, 8, 9, 10 };

    if (keysym >= 'a' && keysym <= 'z')
        return letters[keysym - 'a'];
    if (keysym >= 'A' && keysym <= 'Z')
        return letters[keysym - 'A'];
    if (keysym >= '0' && keysym <= '9')
        return digits[keysym - '0'];
    switch (keysym) {
    case 0x20: return 57;
    case 0x21: return 2;
    case 0x22: return 40;
    case 0x23: return 4;
    case 0x24: return 5;
    case 0x25: return 6;
    case 0x26: return 8;
    case 0x27: return 40;
    case 0x28: case 0x29: return 10;
    case 0x2a: return 9;
    case 0x2b: return 13;
    case 0x2c: case 0x3c: return 51;
    case 0x2d: case 0x5f: return 12;
    case 0x2e: case 0x3e: return 52;
    case 0x2f: case 0x3f: return 53;
    case 0x3a: case 0x3b: return 39;
    case 0x3d: return 13;
    case 0x40: return 3;
    case 0x5b: case 0x7b: return 26;
    case 0x5c: case 0x7c: return 43;
    case 0x5d: case 0x7d: return 27;
    case 0x5e: return 7;
    case 0x60: case 0x7e: return 41;
    case 0xff08: return 14;
    case 0xff09: return 15;
    case 0xff0d: return 28;
    case 0xff1b: return 1;
    case 0xff50: return 102;
    case 0xff51: return 105;
    case 0xff52: return 103;
    case 0xff53: return 106;
    case 0xff54: return 108;
    case 0xff55: return 104;
    case 0xff56: return 109;
    case 0xff57: return 107;
    case 0xff63: return 110;
    case 0xffff: return 111;
    case 0xffe1: return 42;
    case 0xffe2: return 54;
    case 0xffe3: return 29;
    case 0xffe4: return 97;
    case 0xffe7: return 125;
    case 0xffe8: return 126;
    case 0xffe9: return 56;
    case 0xffea: return 100;
    default:
        if (keysym >= 0xffbe && keysym <= 0xffc9) {
            static const uint16_t function_keys[12] =
                { 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88 };
            return function_keys[keysym - 0xffbe];
        }
        return 0;
    }
}

static int
queue_input_events(struct display_rfb_server *server,
    const struct lx_input_event *events, size_t count)
{
    int status = 0;

    pthread_mutex_lock(&server->mutex);
    if (count > sizeof(server->queued_input) / sizeof(server->queued_input[0]) -
        server->queued_input_count) {
        status = ENOSPC;
    } else {
        memcpy(server->queued_input + server->queued_input_count, events,
            count * sizeof(*events));
        server->queued_input_count += count;
    }
    pthread_mutex_unlock(&server->mutex);
    return status;
}

static int
inject_key(struct display_rfb_server *server, int down, uint32_t keysym)
{
    uint16_t key = keysym_to_key(keysym);
    struct lx_input_event events[2] = {
        { .type = LX_EV_KEY, .code = key, .value = down != 0 },
        { .type = LX_EV_SYN, .code = LX_SYN_REPORT },
    };
    int status;

    if (key == 0)
        return 0;
    status = queue_input_events(server, events, 2);
    if (status == 0) {
        pthread_mutex_lock(&server->mutex);
        server->stats.key_events++;
        pthread_mutex_unlock(&server->mutex);
    }
    return status;
}

static int
inject_pointer(struct display_rfb_server *server, uint8_t buttons,
    uint16_t x, uint16_t y)
{
    struct lx_input_event events[10];
    size_t count = 0;
    int32_t dx, dy;

    if (x >= server->width)
        x = (uint16_t)(server->width - 1U);
    if (y >= server->height)
        y = (uint16_t)(server->height - 1U);
    dx = (int32_t)x - (int32_t)server->pointer_x;
    dy = (int32_t)y - (int32_t)server->pointer_y;
    events[count++] = (struct lx_input_event)
        { .type = LX_EV_ABS, .code = LX_ABS_X, .value = x };
    events[count++] = (struct lx_input_event)
        { .type = LX_EV_ABS, .code = LX_ABS_Y, .value = y };
    if (dx != 0)
        events[count++] = (struct lx_input_event)
            { .type = LX_EV_REL, .code = LX_REL_X, .value = dx };
    if (dy != 0)
        events[count++] = (struct lx_input_event)
            { .type = LX_EV_REL, .code = LX_REL_Y, .value = dy };
    static const uint16_t codes[3] =
        { LX_BTN_LEFT, LX_BTN_MIDDLE, LX_BTN_RIGHT };
    for (unsigned int index = 0; index < 3; index++) {
        uint8_t mask = (uint8_t)(1U << index);
        if ((buttons & mask) != (server->pointer_buttons & mask))
            events[count++] = (struct lx_input_event) { .type = LX_EV_KEY,
                .code = codes[index], .value = (buttons & mask) != 0 };
    }
    events[count++] = (struct lx_input_event)
        { .type = LX_EV_SYN, .code = LX_SYN_REPORT };
    int status = queue_input_events(server, events, count);
    if (status == 0) {
        server->pointer_x = x;
        server->pointer_y = y;
        server->pointer_buttons = buttons;
        pthread_mutex_lock(&server->mutex);
        server->stats.pointer_events++;
        pthread_mutex_unlock(&server->mutex);
    }
    return status;
}

static int
send_server_init(struct display_rfb_server *server, int descriptor)
{
    unsigned char header[24] = {0};
    uint32_t name_length = (uint32_t)strlen(server->name);

    store_be16(header, (uint16_t)server->width);
    store_be16(header + 2, (uint16_t)server->height);
    header[4] = 32;
    header[5] = 24;
    header[6] = 0;
    header[7] = 1;
    store_be16(header + 8, 255);
    store_be16(header + 10, 255);
    store_be16(header + 12, 255);
    header[14] = 16;
    header[15] = 8;
    header[16] = 0;
    store_be32(header + 20, name_length);
    if (write_socket(descriptor, header, sizeof(header)) != 0)
        return EIO;
    return write_socket(descriptor, server->name, name_length);
}

static int
handshake(struct display_rfb_server *server, int descriptor)
{
    static const unsigned char version[] = "RFB 003.008\n";
    unsigned char client_version[12], security[] = { 1, 1 };
    unsigned char selection, shared;
    unsigned char success[4] = {0};
    int status;

    if ((status = write_socket(descriptor, version, 12)) != 0 ||
        (status = read_socket(server, descriptor, client_version,
        sizeof(client_version))) != 0)
        return status;
    if (memcmp(client_version, "RFB 003.008\n", 12) != 0)
        return EPROTO;
    if ((status = write_socket(descriptor, security, sizeof(security))) != 0 ||
        (status = read_socket(server, descriptor, &selection, 1)) != 0)
        return status;
    if (selection != 1)
        return EACCES;
    if ((status = write_socket(descriptor, success, sizeof(success))) != 0 ||
        (status = read_socket(server, descriptor, &shared, 1)) != 0)
        return status;
    (void)shared;
    return send_server_init(server, descriptor);
}

static int
send_raw(struct display_rfb_server *server, int descriptor,
    uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
    for (uint32_t row = 0; row < height; row++) {
        const unsigned char *source = server->wire +
            (size_t)(y + row) * server->stride + (size_t)x * 4U;
        int status = write_socket(descriptor, source, (size_t)width * 4U);
        if (status != 0)
            return status;
    }
    return 0;
}

static int
send_hextile(struct display_rfb_server *server, int descriptor,
    uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
    const unsigned char raw_subencoding = 1;

    for (uint32_t tile_y = 0; tile_y < height; tile_y += 16) {
        uint32_t tile_height = height - tile_y > 16 ? 16 : height - tile_y;
        for (uint32_t tile_x = 0; tile_x < width; tile_x += 16) {
            uint32_t tile_width = width - tile_x > 16 ? 16 : width - tile_x;
            int status = write_socket(descriptor, &raw_subencoding, 1);
            if (status != 0)
                return status;
            status = send_raw(server, descriptor, x + tile_x, y + tile_y,
                tile_width, tile_height);
            if (status != 0)
                return status;
        }
    }
    return 0;
}

static uint64_t
frame_hash(const unsigned char *bytes, size_t length)
{
    uint64_t value = UINT64_C(1469598103934665603);

    while (length-- != 0)
        value = (value ^ *bytes++) * UINT64_C(1099511628211);
    return value;
}

static void
copy_rectangle(struct display_rfb_server *server, unsigned char *destination,
    uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
    for (uint32_t row = 0; row < height; row++) {
        size_t offset = (size_t)(y + row) * server->stride + (size_t)x * 4U;
        memcpy(destination + offset, server->current + offset,
            (size_t)width * 4U);
    }
}

static int
send_update(struct display_rfb_server *server, struct rfb_client *client,
    int incremental, uint32_t request_x, uint32_t request_y,
    uint32_t request_width, uint32_t request_height)
{
    unsigned char message[16] = {0};
    uint32_t x1, y1, x2, y2;
    int encoding, status;

    pthread_mutex_lock(&server->mutex);
    x1 = request_x;
    y1 = request_y;
    x2 = request_x + request_width;
    y2 = request_y + request_height;
    if (x2 > server->width)
        x2 = server->width;
    if (y2 > server->height)
        y2 = server->height;
    if (incremental && client->has_frame && !server->force_full &&
        server->damage_pending) {
        if (x1 < server->damage_x1) x1 = server->damage_x1;
        if (y1 < server->damage_y1) y1 = server->damage_y1;
        if (x2 > server->damage_x2) x2 = server->damage_x2;
        if (y2 > server->damage_y2) y2 = server->damage_y2;
    }
    if (incremental && client->has_frame && !server->force_full) {
        uint32_t found_x1 = x2, found_y1 = y2, found_x2 = x1, found_y2 = y1;
        int found = 0;
        for (uint32_t y = y1; y < y2; y++) {
            const uint32_t *now = (const uint32_t *)(const void *)
                (server->current + (size_t)y * server->stride);
            const uint32_t *old = (const uint32_t *)(const void *)
                (server->previous + (size_t)y * server->stride);
            for (uint32_t x = x1; x < x2; x++) {
                if (now[x] != old[x]) {
                    if (!found || x < found_x1) found_x1 = x;
                    if (!found || y < found_y1) found_y1 = y;
                    if (!found || x + 1 > found_x2) found_x2 = x + 1;
                    if (!found || y + 1 > found_y2) found_y2 = y + 1;
                    found = 1;
                }
            }
        }
        if (!found) {
            store_be16(message + 2, 0);
            pthread_mutex_unlock(&server->mutex);
            return write_socket(client->descriptor, message, 4);
        }
        x1 = found_x1; y1 = found_y1; x2 = found_x2; y2 = found_y2;
    }
    if (x1 >= x2 || y1 >= y2) {
        store_be16(message + 2, 0);
        pthread_mutex_unlock(&server->mutex);
        return write_socket(client->descriptor, message, 4);
    }
    encoding = client->hextile ? RFB_HEXTILE : RFB_RAW;
    message[0] = 0;
    store_be16(message + 2, 1);
    store_be16(message + 4, (uint16_t)x1);
    store_be16(message + 6, (uint16_t)y1);
    store_be16(message + 8, (uint16_t)(x2 - x1));
    store_be16(message + 10, (uint16_t)(y2 - y1));
    store_be32(message + 12, (uint32_t)encoding);
    copy_rectangle(server, server->wire, x1, y1, x2 - x1, y2 - y1);
    copy_rectangle(server, server->previous, x1, y1, x2 - x1, y2 - y1);
    server->force_full = 0;
    if (server->damage_pending && x1 <= server->damage_x1 &&
        y1 <= server->damage_y1 && x2 >= server->damage_x2 &&
        y2 >= server->damage_y2) {
        server->damage_pending = 0;
        server->damage_x1 = server->width;
        server->damage_y1 = server->height;
        server->damage_x2 = server->damage_y2 = 0;
    }
    pthread_mutex_unlock(&server->mutex);

    status = write_socket(client->descriptor, message, sizeof(message));
    if (status == 0) {
        status = encoding == RFB_HEXTILE ? send_hextile(server,
            client->descriptor, x1, y1, x2 - x1, y2 - y1) :
            send_raw(server, client->descriptor, x1, y1, x2 - x1, y2 - y1);
    }
    if (status == 0) {
        pthread_mutex_lock(&server->mutex);
        server->stats.update_counter++;
        if (encoding == RFB_HEXTILE)
            server->stats.hextile_rectangles++;
        else
            server->stats.raw_rectangles++;
        pthread_mutex_unlock(&server->mutex);
        client->has_frame = 1;
    }
    return status;
}

static int
handle_client(struct display_rfb_server *server, int descriptor)
{
    struct rfb_client client = { .descriptor = descriptor, .raw = 1 };
    unsigned char type;
    int status = handshake(server, descriptor);

    while (status == 0 &&
        !atomic_load_explicit(&server->stopping, memory_order_acquire)) {
        status = read_socket(server, descriptor, &type, 1);
        if (status != 0)
            break;
        if (type == 0) {
            unsigned char format[19];
            status = read_socket(server, descriptor, format, sizeof(format));
            if (status == 0 && (format[3] != 32 || format[4] != 24 ||
                format[5] != 0 || format[6] != 1 ||
                load_be16(format + 7) != 255 ||
                load_be16(format + 9) != 255 ||
                load_be16(format + 11) != 255 || format[13] != 16 ||
                format[14] != 8 || format[15] != 0))
                status = EPROTONOSUPPORT;
        } else if (type == 2) {
            unsigned char header[3], encoding_bytes[4];
            status = read_socket(server, descriptor, header, sizeof(header));
            if (status != 0)
                continue;
            uint16_t count = load_be16(header + 1);
            client.raw = client.hextile = 0;
            for (uint16_t index = 0; index < count && status == 0; index++) {
                status = read_socket(server, descriptor, encoding_bytes, 4);
                int32_t encoding = (int32_t)load_be32(encoding_bytes);
                if (encoding == RFB_RAW) client.raw = 1;
                if (encoding == RFB_HEXTILE) client.hextile = 1;
            }
            if (status == 0 && !client.raw && !client.hextile)
                status = EPROTONOSUPPORT;
        } else if (type == 3) {
            unsigned char request[9];
            status = read_socket(server, descriptor, request, sizeof(request));
            if (status == 0)
                status = send_update(server, &client, request[0] != 0,
                    load_be16(request + 1), load_be16(request + 3),
                    load_be16(request + 5), load_be16(request + 7));
        } else if (type == 4) {
            unsigned char event[7];
            status = read_socket(server, descriptor, event, sizeof(event));
            if (status == 0)
                status = inject_key(server, event[0] != 0,
                    load_be32(event + 3));
        } else if (type == 5) {
            unsigned char event[5];
            status = read_socket(server, descriptor, event, sizeof(event));
            if (status == 0)
                status = inject_pointer(server, event[0],
                    load_be16(event + 1), load_be16(event + 3));
        } else if (type == 6) {
            unsigned char header[7], discard[256];
            status = read_socket(server, descriptor, header, sizeof(header));
            uint32_t remaining = status == 0 ? load_be32(header + 3) : 0;
            if (remaining > (1U << 20))
                status = EOVERFLOW;
            while (status == 0 && remaining != 0) {
                size_t amount = remaining > sizeof(discard) ?
                    sizeof(discard) : remaining;
                status = read_socket(server, descriptor, discard, amount);
                remaining -= (uint32_t)amount;
            }
        } else {
            status = EPROTO;
        }
    }
    return status;
}

static void *
server_main(void *opaque)
{
    struct display_rfb_server *server = opaque;

    while (!atomic_load_explicit(&server->stopping, memory_order_acquire)) {
        struct pollfd pollfds[2] = {
            { .fd = server->listener, .events = POLLIN },
            { .fd = server->wake[0], .events = POLLIN },
        };
        int result;

        do {
            result = poll(pollfds, 2, -1);
        } while (result < 0 && errno == EINTR);
        if (result < 0)
            break;
        if (pollfds[1].revents & POLLIN)
            drain_wake(server);
        if (atomic_load_explicit(&server->stopping, memory_order_acquire))
            break;
        if (pollfds[0].revents & POLLIN) {
            int client = accept(server->listener, NULL, NULL);
            if (client >= 0) {
                atomic_store_explicit(&server->client_fd, client,
                    memory_order_release);
                (void)handle_client(server, client);
                atomic_store_explicit(&server->client_fd, -1,
                    memory_order_release);
                (void)close(client);
            }
        }
    }
    return NULL;
}

/* ---- FRAME_READ capture and server lifecycle ---- */
static int
frame_read(int ctl_number, uint32_t scanout, void *buf, uint32_t buf_len, struct lkl_ctl_frame_read_args *out)
{
    struct lkl_ctl_frame_read_args a = { .size = sizeof(a), .buf = buf, .buf_len = buf_len, .scanout = scanout };

    if (syscall(ctl_number, LKL_CTL_FRAME_READ, &a) == -1)
        return errno;
    *out = a;
    return 0;
}

static int
capture_scanout_locked(struct display_rfb_server *server)
{
    struct lkl_ctl_frame_read_args a;
    uint64_t hash;
    int status = frame_read(server->ctl_number, server->scanout_id, server->current, (uint32_t)server->frame_bytes, &a);

    if (status != 0)
        return status;
    if (a.out_width != server->width || a.out_height != server->height || a.out_stride != server->stride)
        return EPROTO;             /* the presenter only follows same-mode flips (as before) */
    hash = frame_hash(server->current, server->frame_bytes);
    if (!server->observed_valid || hash != server->observed_hash) {
        server->observed_hash = hash;
        server->observed_valid = 1;
        server->stats.frame_counter++;
    }
    server->frame_seq = a.out_seq;
    return 0;
}

static int
allocate_frames(struct display_rfb_server *server, uint32_t width, uint32_t height, uint32_t stride)
{
    uint64_t bytes64 = (uint64_t)stride * height;
    uint8_t *current, *previous, *wire;

    if (width == 0 || height == 0 || width > RFB_MAX_DIMENSION || height > RFB_MAX_DIMENSION || stride < width * 4U ||
        bytes64 > SIZE_MAX)
        return EINVAL;
    current = malloc((size_t)bytes64);
    previous = calloc(1, (size_t)bytes64);
    wire = malloc((size_t)bytes64);
    if (current == NULL || previous == NULL || wire == NULL) {
        free(current);
        free(previous);
        free(wire);
        return ENOMEM;
    }
    server->current = current;
    server->previous = previous;
    server->wire = wire;
    server->frame_bytes = (size_t)bytes64;
    server->width = width;
    server->height = height;
    server->stride = stride;
    server->force_full = 1;
    server->damage_x1 = 0;
    server->damage_y1 = 0;
    server->damage_x2 = width;
    server->damage_y2 = height;
    server->damage_pending = 1;
    return 0;
}

static int
rfb_server_start(int ctl_number, uint32_t scanout_id, unsigned int port, uint32_t width, uint32_t height, uint32_t stride,
    struct display_rfb_server **out)
{
    struct sockaddr_in endpoint = { .sin_family = AF_INET };
    struct display_rfb_server *server;
    int flags, reuse = 1, status;

    *out = NULL;
    if (port == 0 || port > 65535)
        return EINVAL;
    server = calloc(1, sizeof(*server));
    if (server == NULL)
        return ENOMEM;
    server->listener = server->wake[0] = server->wake[1] = -1;
    atomic_store_explicit(&server->client_fd, -1, memory_order_relaxed);
    server->ctl_number = ctl_number;
    server->scanout_id = scanout_id;
    (void)snprintf(server->name, sizeof(server->name), "LKL VKMS scanout");
    if ((status = pthread_mutex_init(&server->mutex, NULL)) != 0)
        goto fail;
    if ((status = allocate_frames(server, width, height, stride)) != 0)
        goto fail_mutex;
    if ((status = capture_scanout_locked(server)) != 0)
        goto fail_mutex;
    if (pipe(server->wake) != 0) {
        status = errno;
        goto fail_mutex;
    }
    for (unsigned int index = 0; index < 2; index++) {
        flags = fcntl(server->wake[index], F_GETFL);
        if (flags < 0 || fcntl(server->wake[index], F_SETFL, flags | O_NONBLOCK) != 0) {
            status = errno;
            goto fail_mutex;
        }
    }
    server->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (server->listener < 0) {
        status = errno;
        goto fail_mutex;
    }
    endpoint.sin_port = htons((uint16_t)port);
    endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (setsockopt(server->listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0 ||
        bind(server->listener, (const struct sockaddr *)&endpoint, sizeof(endpoint)) != 0 || listen(server->listener, 4) != 0) {
        status = errno;
        goto fail_mutex;
    }
    if ((status = pthread_create(&server->thread, NULL, server_main, server)) != 0)
        goto fail_mutex;
    *out = server;
    return 0;

fail_mutex:
    if (server->listener >= 0) close(server->listener);
    if (server->wake[0] >= 0) close(server->wake[0]);
    if (server->wake[1] >= 0) close(server->wake[1]);
    free(server->current);
    free(server->previous);
    free(server->wire);
    pthread_mutex_destroy(&server->mutex);
fail:
    free(server);
    return status;
}

/* Recapture after the guest changed the active framebuffer; the next update is a full one. */
static int
rfb_server_set_scanout(struct display_rfb_server *server)
{
    int status;

    pthread_mutex_lock(&server->mutex);
    memset(server->previous, 0, server->frame_bytes);
    server->force_full = 1;
    server->damage_pending = 1;
    server->damage_x1 = server->damage_y1 = 0;
    server->damage_x2 = server->width;
    server->damage_y2 = server->height;
    status = capture_scanout_locked(server);
    pthread_mutex_unlock(&server->mutex);
    if (status == 0)
        wake_server(server);
    return status;
}

/* Move the queued RFB input events to the caller (who forwards them to Linux). */
static size_t
rfb_server_take_input(struct display_rfb_server *server, struct lx_input_event *events, size_t capacity)
{
    size_t count;

    pthread_mutex_lock(&server->mutex);
    count = server->queued_input_count < capacity ? server->queued_input_count : capacity;
    memcpy(events, server->queued_input, count * sizeof(events[0]));
    memmove(server->queued_input, server->queued_input + count, (server->queued_input_count - count) * sizeof(events[0]));
    server->queued_input_count -= count;
    pthread_mutex_unlock(&server->mutex);
    return count;
}

static void
rfb_server_get_stats(struct display_rfb_server *server, struct display_rfb_stats *stats)
{
    pthread_mutex_lock(&server->mutex);
    *stats = server->stats;
    pthread_mutex_unlock(&server->mutex);
}

static int
rfb_server_stop(struct display_rfb_server *server)
{
    int status = 0, client;

    atomic_store_explicit(&server->stopping, 1, memory_order_release);
    wake_server(server);
    client = atomic_load_explicit(&server->client_fd, memory_order_acquire);
    if (client >= 0)
        (void)shutdown(client, SHUT_RDWR);
    if (pthread_join(server->thread, NULL) != 0)
        status = EIO;
    if (server->listener >= 0 && close(server->listener) != 0 && status == 0)
        status = errno;
    if (server->wake[0] >= 0) (void)close(server->wake[0]);
    if (server->wake[1] >= 0) (void)close(server->wake[1]);
    pthread_mutex_destroy(&server->mutex);
    free(server->current);
    free(server->previous);
    free(server->wire);
    free(server);
    return status;
}

/* ---- orchestration (the legacy runtime's RFB path, fixtures/display_drm.c) ---- */
#define AUDIO_RATE 48000U

struct guest_state {
    int scanout_ok, evdev_ok, audio_ok, input_ready, key_seen, flipped, done, error;
    char error_step[48];
    int error_errno;
    uint32_t fb_id, width, height, pitch, checksum, flip_fb_id;
    uint32_t audio_frames, audio_checksum;
    uint32_t second_fb_id;
    int second_errno;
    int16_t *audio;
};

static int ctl_fd_number;

static uint64_t
now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000U + (uint64_t)t.tv_nsec / 1000000U;
}

static uint32_t
remaining_ms(uint64_t deadline, uint32_t cap)
{
    uint64_t now = now_ms();

    if (now >= deadline)
        return 0;
    return deadline - now < cap ? (uint32_t)(deadline - now) : cap;
}

static uint64_t
capped_deadline(uint64_t deadline, uint32_t limit_ms)
{
    uint64_t phase = now_ms() + limit_ms;

    return phase < deadline ? phase : deadline;
}

static int
console_op(uint32_t flags, void *buf, uint32_t length, uint32_t timeout_ms, uint32_t *out_len)
{
    struct lkl_ctl_console_args a = { .size = sizeof(a), .flags = flags, .buf = buf, .buf_len = length, .timeout_ms = timeout_ms };

    if (syscall(ctl_fd_number, LKL_CTL_CONSOLE, &a) == -1)
        return errno;
    if (a.out_len > length)
        return EPROTO;
    *out_len = a.out_len;
    return 0;
}

static int
console_write_line(const char *text, uint64_t deadline)
{
    size_t length = strlen(text), done = 0;
    int status = 0;

    while (done < length) {
        uint32_t accepted = 0, pause_ms;
        struct timespec pause;

        if (remaining_ms(deadline, 1) == 0) {
            status = ETIMEDOUT;
            break;
        }
        /* Poll instead of a kernel wait that can restart its timeout after
         * each wake. EAGAIN is native backpressure, not a completed write. */
        status = console_op(LKL_CONSOLE_WRITE_IN, (char *)text + done, (uint32_t)(length - done), 0, &accepted);
        if (status != 0 && status != EAGAIN)
            break;
        done += accepted;
        if (accepted != 0)
            continue;
        pause_ms = remaining_ms(deadline, 5);
        pause.tv_sec = 0;
        pause.tv_nsec = (long)pause_ms * 1000000L;
        if (pause_ms != 0)
            nanosleep(&pause, NULL);
    }
    if (done == length)
        return 0;
    fprintf(stderr, "{\"operation\":\"rfb\",\"step\":\"console-write\",\"accepted\":%zu,\"requested\":%zu,\"errno\":%d}\n",
        done, length, status);
    return status;
}

static uint64_t
json_number(const char *line, const char *key, int *found)
{
    const char *p = strstr(line, key);

    if (p == NULL) {
        *found = 0;
        return 0;
    }
    *found = 1;
    return strtoull(p + strlen(key), NULL, 10);
}

static void
handle_guest_line(struct guest_state *g, const char *line)
{
    int f;

    if (strstr(line, "\"fixture\":\"desktop_guest\"") == NULL)
        return;
    if (strstr(line, "\"event\":\"error\"") != NULL) {
        const char *step = strstr(line, "\"step\":\"");

        g->error = 1;
        if (step != NULL) {
            size_t n = strcspn(step + 8, "\"");
            snprintf(g->error_step, sizeof(g->error_step), "%.*s", (int)(n < sizeof(g->error_step) - 1 ? n : sizeof(g->error_step) - 1), step + 8);
        }
        g->error_errno = (int)json_number(line, "\"errno\":", &f);
    } else if (strstr(line, "\"event\":\"scanout\"") != NULL) {
        g->fb_id = (uint32_t)json_number(line, "\"fb_id\":", &f);
        g->width = (uint32_t)json_number(line, "\"width\":", &f);
        g->height = (uint32_t)json_number(line, "\"height\":", &f);
        g->pitch = (uint32_t)json_number(line, "\"pitch\":", &f);
        g->checksum = (uint32_t)json_number(line, "\"checksum\":", &f);
        g->second_fb_id = (uint32_t)json_number(line, "\"second_opener_fb_id\":", &f);
        g->second_errno = (int)json_number(line, "\"second_opener_errno\":", &f);
        g->scanout_ok = 1;
    } else if (strstr(line, "\"event\":\"evdev\"") != NULL) {
        g->evdev_ok = 1;
    } else if (strstr(line, "\"event\":\"audio\"") != NULL) {
        const char *hex = strstr(line, "\"samples_hex\":\"");

        g->audio_frames = (uint32_t)json_number(line, "\"frames\":", &f);
        g->audio_checksum = (uint32_t)json_number(line, "\"checksum\":", &f);
        if (hex != NULL && g->audio_frames != 0 && g->audio_frames <= 65536U) {
            hex += strlen("\"samples_hex\":\"");
            g->audio = calloc(g->audio_frames, sizeof(int16_t));
            if (g->audio != NULL) {
                uint32_t n;
                for (n = 0; n < g->audio_frames; n++) {
                    char digits[5] = {0};
                    memcpy(digits, hex + (size_t)n * 4U, 4);
                    g->audio[n] = (int16_t)strtoul(digits, NULL, 16);
                }
                g->audio_ok = 1;
            }
        }
    } else if (strstr(line, "\"event\":\"input_ready\"") != NULL) {
        g->input_ready = 1;
    } else if (strstr(line, "\"event\":\"key_seen\"") != NULL) {
        g->key_seen = 1;
    } else if (strstr(line, "\"event\":\"flipped\"") != NULL) {
        g->flip_fb_id = (uint32_t)json_number(line, "\"fb_id\":", &f);
        g->flipped = 1;
    } else if (strstr(line, "\"event\":\"done\"") != NULL) {
        g->done = 1;
    }
}

struct line_buffer {
    char *data;
    size_t used, capacity;
};

/* Read both console rings for up to timeout_ms of blocking on stdout; complete stdout lines go to the guest parser. */
static int
pump_console(struct guest_state *g, struct line_buffer *lines, uint32_t timeout_ms, uint64_t deadline)
{
    unsigned char chunk[8192];
    uint32_t got = 0;
    int status = console_op(LKL_CONSOLE_READ_OUT, chunk, sizeof(chunk), timeout_ms, &got);
    char *newline;

    if (status != 0)
        return status;
    if (got != 0 && getenv("LKLCTL_RFB_TRACE") != NULL)
        fprintf(stderr, "[guest stdout] %.*s", (int)got, (const char *)chunk);
    if (got != 0) {
        if (lines->used + got + 1 > lines->capacity) {
            size_t capacity = lines->capacity == 0 ? 65536 : lines->capacity * 2;
            char *grown;

            while (capacity < lines->used + got + 1)
                capacity *= 2;
            if (capacity > (4U << 20))
                return EFBIG;
            grown = realloc(lines->data, capacity);
            if (grown == NULL)
                return ENOMEM;
            lines->data = grown;
            lines->capacity = capacity;
        }
        memcpy(lines->data + lines->used, chunk, got);
        lines->used += got;
        lines->data[lines->used] = '\0';
        while ((newline = memchr(lines->data, '\n', lines->used)) != NULL) {
            size_t length = (size_t)(newline - lines->data);

            *newline = '\0';
            handle_guest_line(g, lines->data);
            lines->used -= length + 1;
            memmove(lines->data, newline + 1, lines->used);
            lines->data[lines->used] = '\0';
        }
    }
    /* stderr must not fill and stall the guest; its content is not part of any assertion */
    do {
        status = console_op(LKL_CONSOLE_READ_ERR, chunk, sizeof(chunk), 0, &got);
        if (status == 0 && got != 0 && getenv("LKLCTL_RFB_TRACE") != NULL)
            fprintf(stderr, "[guest stderr] %.*s", (int)got, (const char *)chunk);
        if (status == 0 && remaining_ms(deadline, 1) == 0)
            return ETIMEDOUT;
    } while (status == 0 && got == sizeof(chunk));
    return status;
}


static uint32_t
frame_checksum32(const unsigned char *pixels, uint32_t width, uint32_t height, uint32_t stride)
{
    uint32_t value = 2166136261U;

    for (uint32_t y = 0; y < height; y++)
        for (size_t x = 0; x < (size_t)width * 4U; x++)
            value = (value ^ pixels[(size_t)y * stride + x]) * 16777619U;
    return value;
}

/* Wait until pred(g) holds, forwarding RFB input to Linux meanwhile.  0, or an errno (ETIMEDOUT / guest error / console). */
static int
wait_for(struct guest_state *g, struct line_buffer *lines, struct display_rfb_server *server, int (*pred)(const struct guest_state *),
    uint32_t limit_ms, uint64_t orchestration_deadline, const char *what)
{
    uint64_t deadline = capped_deadline(orchestration_deadline, limit_ms);

    for (;;) {
        struct lx_input_event events[64];
        size_t count;
        uint32_t wait_ms = remaining_ms(deadline, 20);
        int status;

        if (wait_ms == 0)
            goto timed_out;
        status = pump_console(g, lines, wait_ms, orchestration_deadline);

        if (status != 0)
            return status;
        if (g->error) {
            fprintf(stderr, "{\"operation\":\"rfb\",\"guest_error\":\"%s\",\"errno\":%d,\"while\":\"%s\"}\n", g->error_step, g->error_errno, what);
            return EIO;
        }
        if (remaining_ms(orchestration_deadline, 1) == 0)
            goto timed_out;
        if (pred(g))
            return 0;
        if (server != NULL && g->input_ready) {
            while ((count = rfb_server_take_input(server, events, 64)) != 0) {
                for (size_t n = 0; n < count; n++) {
                    char line[64];

                    snprintf(line, sizeof(line), "ev %u %u %d\n", events[n].type, events[n].code, events[n].value);
                    /* A short polling slice may expire, but must not abandon
                     * an accepted prefix. Only the enclosing operation's
                     * deadline can terminate an in-flight input line. */
                    if ((status = console_write_line(line, orchestration_deadline)) != 0)
                        return status;
                }
            }
        }
        if (remaining_ms(deadline, 1) == 0)
            goto timed_out;
    }
timed_out:
    fprintf(stderr, "{\"operation\":\"rfb\",\"timeout\":\"%s\"}\n", what);
    return ETIMEDOUT;
}

static int pred_scanout(const struct guest_state *g) { return g->scanout_ok && g->evdev_ok && g->audio_ok; }
static int pred_input(const struct guest_state *g) { return g->input_ready; }
static int pred_key(const struct guest_state *g) { return g->key_seen; }
static int pred_flip(const struct guest_state *g) { return g->flipped; }
static int pred_done(const struct guest_state *g) { return g->done; }

static int
spawn_guest(const char *path, int *pid)
{
    static const char environment[] = "PATH=/sbin:/bin:/usr/sbin:/usr/bin\0HOME=/root";
    struct lkl_ctl_spawn_args a = { .size = sizeof(a), .flags = LKL_SPAWN_F_CONSOLE, .envp_buf = environment,
        .envp_len = sizeof(environment), .envc = 2 };

    a.path = path;
    a.argv_buf = path;
    a.argv_len = (lkl_u32)strlen(path) + 1;
    a.argc = 1;
    if (syscall(ctl_fd_number, LKL_CTL_SPAWN, &a) == -1)
        return errno;
    if (a.out_linux_errno != 0)
        return a.out_linux_errno;
    *pid = a.out_pid;
    return 0;
}

static int
rfb_usage(void)
{
    fprintf(stderr, "usage: lklctl rfb --port N [--png FILE] [--wav FILE] [--guest PATH] [--timeout SECONDS]\n");
    return 2;
}

int
lklctl_rfb(int ctl_number, int argc, char **argv)
{
    const char *png = "lkl-display-vkms.png", *wav = "lkl-audio-loopback.wav", *guest = "/mnt/fixtures/desktop_guest-linux";
    unsigned long port = 0, timeout_s = 120;
    struct guest_state g = { .scanout_ok = 0 };
    struct line_buffer lines = { .data = NULL };
    struct display_rfb_server *server = NULL;
    struct display_rfb_stats stats = { .frame_counter = 0 };
    struct lkl_ctl_frame_read_args first = { .size = 0 }, flip = { .size = 0 };
    unsigned char *pixels = NULL;
    uint32_t first_checksum = 0, flip_checksum = 0, guest_status_seen = 0;
    int pid = 0, status = 0, wait_status = -1, passed = 0;
    uint64_t deadline, updates_deadline, exit_deadline;

    for (int n = 0; n < argc; n++) {
        if (n + 1 >= argc)
            return rfb_usage();
        if (!strcmp(argv[n], "--port")) port = strtoul(argv[++n], NULL, 10);
        else if (!strcmp(argv[n], "--png")) png = argv[++n];
        else if (!strcmp(argv[n], "--wav")) wav = argv[++n];
        else if (!strcmp(argv[n], "--guest")) guest = argv[++n];
        else if (!strcmp(argv[n], "--timeout")) timeout_s = strtoul(argv[++n], NULL, 10);
        else return rfb_usage();
    }
    if (port == 0 || port > 65535 || timeout_s == 0 || timeout_s > 3600)
        return rfb_usage();
    ctl_fd_number = ctl_number;
    deadline = now_ms() + (uint64_t)timeout_s * 1000U;

    if ((status = spawn_guest(guest, &pid)) != 0) {
        fprintf(stderr, "{\"operation\":\"rfb\",\"step\":\"spawn\",\"errno\":%d}\n", status);
        goto out;
    }
    if ((status = wait_for(&g, &lines, NULL, pred_scanout, 60000, deadline, "scanout/evdev/audio")) != 0)
        goto out;
    /* FRAME_READ must return exactly the frame the guest wrote and verified through its own mapping. */
    pixels = malloc((size_t)g.pitch * g.height);
    if (pixels == NULL) { status = ENOMEM; goto out; }
    if ((status = frame_read(ctl_number, 0, pixels, g.pitch * g.height, &first)) != 0) {
        fprintf(stderr, "{\"operation\":\"rfb\",\"step\":\"frame-read\",\"errno\":%d,\"guest_fb_id\":%u,\"second_opener_fb_id\":%u,\"second_opener_errno\":%d}\n",
            status, g.fb_id, g.second_fb_id, g.second_errno);
        goto out;
    }
    first_checksum = frame_checksum32(pixels, first.out_width, first.out_height, first.out_stride);
    if (first.out_width != g.width || first.out_height != g.height || first.out_stride != g.pitch ||
        first.out_format != LKL_FRAME_FORMAT_XRGB8888 || first_checksum != g.checksum || first.out_len != g.pitch * g.height) {
        fprintf(stderr, "{\"operation\":\"rfb\",\"step\":\"frame-compare\",\"width\":%u,\"height\":%u,\"stride\":%u,\"format\":%u,\"len\":%u,\"checksum\":%u,\"guest_checksum\":%u}\n",
            first.out_width, first.out_height, first.out_stride, first.out_format, first.out_len, first_checksum, g.checksum);
        status = EIO;
        goto out;
    }
    if (display_write_png(png, (const uint32_t *)(const void *)pixels, g.width, g.height, g.pitch) != 0 ||
        display_write_wav(wav, g.audio, g.audio_frames, AUDIO_RATE, 1) != 0) {
        status = EIO;
        goto out;
    }
    if ((status = rfb_server_start(ctl_number, 0, (unsigned int)port, g.width, g.height, g.pitch, &server)) != 0) {
        fprintf(stderr, "{\"operation\":\"rfb\",\"step\":\"server-start\",\"errno\":%d}\n", status);
        goto out;
    }
    {
        char line[64];

        snprintf(line, sizeof(line), "input %u %u\n", g.width, g.height);
        if ((status = console_write_line(line, deadline)) != 0)
            goto out;
    }
    if ((status = wait_for(&g, &lines, server, pred_input, 15000, deadline, "input_ready")) != 0)
        goto out;
    if ((status = wait_for(&g, &lines, server, pred_key, 45000, deadline, "RFB key reaching evdev")) != 0)
        goto out;
    if ((status = console_write_line("flip\n", deadline)) != 0)
        goto out;
    if ((status = wait_for(&g, &lines, server, pred_flip, 15000, deadline, "page flip")) != 0)
        goto out;
    if (g.flip_fb_id == g.fb_id) { status = EIO; goto out; }
    if ((status = frame_read(ctl_number, 0, pixels, g.pitch * g.height, &flip)) != 0)
        goto out;
    flip_checksum = frame_checksum32(pixels, flip.out_width, flip.out_height, flip.out_stride);
    if (flip.out_seq == first.out_seq || flip_checksum == first_checksum) {     /* the exported frame must have followed the flip */
        fprintf(stderr, "{\"operation\":\"rfb\",\"step\":\"flip-not-followed\",\"seq_first\":%llu,\"seq_flip\":%llu}\n",
            (unsigned long long)first.out_seq, (unsigned long long)flip.out_seq);
        status = EIO;
        goto out;
    }
    if ((status = rfb_server_set_scanout(server)) != 0)
        goto out;
    updates_deadline = capped_deadline(deadline, 15000);
    for (;;) {
        rfb_server_get_stats(server, &stats);
        if (remaining_ms(updates_deadline, 1) == 0) { status = ETIMEDOUT; goto out; }
        if (stats.update_counter >= 2 && stats.pointer_events != 0 && stats.key_events >= 2)
            break;
        if ((status = wait_for(&g, &lines, server, pred_done, 10, updates_deadline, "RFB updates")) == 0)
            break;                                                         /* guest finished by itself: not expected */
        if (status != ETIMEDOUT)
            goto out;
        status = 0;
    }
    rfb_server_get_stats(server, &stats);
    if (stats.frame_counter < 2 || stats.update_counter < 2 || stats.pointer_events == 0 || stats.key_events < 2) {
        status = ETIMEDOUT;
        goto out;
    }
    if ((status = console_write_line("finish\n", deadline)) != 0)
        goto out;
    if ((status = wait_for(&g, &lines, server, pred_done, 15000, deadline, "guest done")) != 0)
        goto out;
    exit_deadline = capped_deadline(deadline, 10000);
    for (;;) {
        struct lkl_ctl_wait_args w = { .size = sizeof(w), .pid = pid, .options = 1 };
        uint32_t pause_ms;

        if (remaining_ms(exit_deadline, 1) == 0) { status = ETIMEDOUT; goto out; }

        if (syscall(ctl_number, LKL_CTL_WAIT, &w) == -1) { status = errno; goto out; }
        if (remaining_ms(exit_deadline, 1) == 0) { status = ETIMEDOUT; goto out; }
        if (w.out_pid == pid) {
            wait_status = w.out_status;
            guest_status_seen = 1;
            break;
        }
        pause_ms = remaining_ms(exit_deadline, 20);
        usleep(pause_ms * 1000U);
    }
    passed = guest_status_seen && wait_status == 0;
    if (!passed)
        status = EIO;
out:
    if (server != NULL && rfb_server_stop(server) != 0 && status == 0) {
        status = EIO;
        passed = 0;
    }
    printf("{\"operation\":\"rfb\",\"ok\":%s,\"errno\":%d,\"guest_pid\":%d,\"guest_wait_status\":%d,\"width\":%u,\"height\":%u,\"pitch\":%u,"
        "\"scanout_checksum\":%u,\"frame_checksum\":%u,\"flip_checksum\":%u,\"fb_initial\":%u,\"fb_flip\":%u,\"seq_first\":%llu,\"seq_flip\":%llu,"
        "\"evdev_ok\":%d,\"audio_frames\":%u,\"audio_checksum\":%u,\"rfb_port\":%lu,\"rfb_frames\":%llu,\"rfb_updates\":%llu,"
        "\"raw_rectangles\":%llu,\"hextile_rectangles\":%llu,\"pointer_events\":%llu,\"key_events\":%llu}\n",
        passed ? "true" : "false", status, pid, wait_status, g.width, g.height, g.pitch, g.checksum, first_checksum, flip_checksum, g.fb_id,
        g.flip_fb_id, (unsigned long long)first.out_seq, (unsigned long long)flip.out_seq, g.evdev_ok, g.audio_frames, g.audio_checksum, port,
        (unsigned long long)stats.frame_counter, (unsigned long long)stats.update_counter, (unsigned long long)stats.raw_rectangles,
        (unsigned long long)stats.hextile_rectangles, (unsigned long long)stats.pointer_events, (unsigned long long)stats.key_events);
    free(pixels);
    free(g.audio);
    free(lines.data);
    return passed ? 0 : 1;
}
