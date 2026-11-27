#define _POSIX_C_SOURCE 200809L
#include "ps5log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define RING_LINES 256
/* One ring line holds a whole message (ps5log formats up to 4096 bytes): the M144 profile lines (owner_regions, lkl_acct run,
 * fiber_stuck_census) were cut into prefix-less continuation lines at 1023 bytes. */
#define LINE_BYTES 4160
#define MAX_CLIENTS 16

struct client {
    int fd;
    uint64_t next;
    size_t offset;
    uint64_t dropped;
    char notice[160];
    size_t notice_length;
    size_t notice_offset;
    int notice_newline;
};

_Static_assert(ATOMIC_INT_LOCK_FREE == 2,
    "fatal logger requires lock-free fd slots");
static _Atomic int emergency_fds[MAX_CLIENTS];
static struct client clients[MAX_CLIENTS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t space_available = PTHREAD_COND_INITIALIZER;
static char ring[RING_LINES][LINE_BYTES];
static size_t lengths[RING_LINES];
static uint64_t next_line;
static uint64_t retained_line;
static int backpressure_enabled;
static char log_name[64] = "lklfb";
static int listener = -1;
/* No logger thread may exist until the native zygote has been born. */
static volatile sig_atomic_t early_listener;
static uint16_t early_port;
static char early_records[4096];
static volatile sig_atomic_t early_length;

static uint64_t
monotonic_ms(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return (0);
    return ((uint64_t)now.tv_sec * 1000 +
        (uint64_t)now.tv_nsec / 1000000);
}
static uint64_t
monotonic_ns(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return (0);
    return ((uint64_t)now.tv_sec * UINT64_C(1000000000) +
        (uint64_t)now.tv_nsec);
}


static int
nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);

    return (flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK));
}

static int
suppress_sigpipe(int fd)
{
#if defined(SO_NOSIGPIPE)
    int one = 1;
    return (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)));
#else
    (void)fd;
    return (0);
#endif
}

static void
disconnect_client(struct client *client)
{
    atomic_store_explicit(&emergency_fds[client - clients], 0,
        memory_order_release);
    close(client->fd);
    client->fd = -1;
}

static void
skip_overrun(struct client *client, uint64_t oldest)
{
    if (client->next >= oldest)
        return;
    client->dropped += oldest - client->next;
    client->next = oldest;
    /* An overwritten, partially sent line must end before the notice. */
    if (client->offset != 0)
        client->notice_newline = 1;
    client->offset = 0;
}

static void
advance_retained_line(void)
{
    uint64_t minimum = next_line;
    int connected = 0;

    if (!backpressure_enabled)
        return;
    for (size_t index = 0; index < MAX_CLIENTS; ++index) {
        if (clients[index].fd < 0)
            continue;
        connected = 1;
        if (clients[index].next < minimum)
            minimum = clients[index].next;
    }
    if (connected && minimum > retained_line) {
        retained_line = minimum;
        pthread_cond_broadcast(&space_available);
    }
}

static void *
serve(void *unused)
{
    (void)unused;
    for (;;) {
        struct pollfd incoming = { .fd = listener, .events = POLLIN };
        int ready = poll(&incoming, 1, 10);

        if (ready > 0 && (incoming.revents & POLLIN) != 0) {
            for (size_t accepted = 0; accepted < MAX_CLIENTS; ++accepted) {
                int fd = accept(listener, NULL, NULL);
                size_t index;

                if (fd < 0)
                    break;
                if (nonblocking(fd) < 0 || suppress_sigpipe(fd) < 0) {
                    close(fd);
                    continue;
                }
                pthread_mutex_lock(&lock);
                for (index = 0; index < MAX_CLIENTS &&
                    clients[index].fd >= 0; ++index)
                    ;
                if (index == MAX_CLIENTS) {
                    pthread_mutex_unlock(&lock);
                    close(fd);
                    continue;
                }
                clients[index].next = backpressure_enabled ? retained_line :
                    (next_line > RING_LINES ? next_line - RING_LINES : 0);
                clients[index].offset = 0;
                clients[index].dropped = 0;
                clients[index].notice_length = 0;
                clients[index].notice_offset = 0;
                clients[index].notice_newline = 0;
                clients[index].fd = fd;
                atomic_store_explicit(&emergency_fds[index], fd + 1,
                    memory_order_release);
                pthread_mutex_unlock(&lock);
            }
        }
        for (size_t index = 0; index < MAX_CLIENTS; ++index) {
            struct client *client = &clients[index];

            pthread_mutex_lock(&lock);
            if (client->fd < 0) {
                pthread_mutex_unlock(&lock);
                continue;
            }
            if (next_line - client->next > RING_LINES)
                skip_overrun(client, next_line - RING_LINES);
            if (client->notice_length == 0 && client->dropped != 0) {
                int length = snprintf(client->notice,
                    sizeof(client->notice), "%s[%" PRIu64
                    " ms] %s: log_overrun dropped=%" PRIu64 "\n",
                    client->notice_newline ? "\n" : "",
                    monotonic_ms(), log_name, client->dropped);
                client->notice_length = (size_t)length;
                client->notice_offset = 0;
                client->notice_newline = 0;
                client->dropped = 0;
            }
            while (client->notice_offset < client->notice_length) {
                int flags = 0;
#ifdef MSG_NOSIGNAL
                flags |= MSG_NOSIGNAL;
#endif
                ssize_t sent = send(client->fd,
                    client->notice + client->notice_offset,
                    client->notice_length - client->notice_offset, flags);
                if (sent < 0 && errno == EINTR)
                    continue;
                if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                    goto done_sending;
                if (sent <= 0) {
                    disconnect_client(client);
                    goto done_sending;
                }
                client->notice_offset += (size_t)sent;
            }
            client->notice_length = 0;
            client->notice_offset = 0;
            if (client->dropped != 0)
                goto done_sending;
            while (client->next < next_line) {
                size_t slot = client->next % RING_LINES;
                int flags = 0;
#ifdef MSG_NOSIGNAL
                flags |= MSG_NOSIGNAL;
#endif
                ssize_t sent = send(client->fd,
                    ring[slot] + client->offset,
                    lengths[slot] - client->offset, flags);
                if (sent < 0 && errno == EINTR)
                    continue;
                if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                    break;
                if (sent <= 0) {
                    disconnect_client(client);
                    break;
                }
                client->offset += (size_t)sent;
                if (client->offset == lengths[slot]) {
                    client->next++;
                    client->offset = 0;
                }
            }
done_sending:
            advance_retained_line();
            if (client->fd >= 0) {
                char byte;
                ssize_t count = recv(client->fd, &byte, 1, 0);
                if (count == 0 || (count < 0 && errno != EAGAIN &&
                    errno != EWOULDBLOCK && errno != EINTR)) {
                    disconnect_client(client);
                    advance_retained_line();
                }
            }
            pthread_mutex_unlock(&lock);
        }
    }
    return (NULL);
}

static int
open_listener(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    struct sockaddr_in address;

    if (fd < 0)
        return (-1);
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0 ||
        nonblocking(fd) < 0 ||
        bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        listen(fd, MAX_CLIENTS) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return (-1);
    }
#if !defined(MSG_NOSIGNAL) && !defined(SO_NOSIGPIPE)
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        int saved = errno;
        close(fd);
        errno = saved;
        return (-1);
    }
#endif
    return (fd);
}

int
ps5log_early_listen(uint16_t port)
{
    if (listener >= 0) {
        errno = EALREADY;
        return (-1);
    }
    listener = open_listener(port);
    if (listener < 0)
        return (-1);
    early_port = port;
    early_listener = 1;
    return (0);
}

int
ps5log_early_active(void)
{
    return (early_listener != 0);
}

void
ps5log_early_note(const char *message, size_t length)
{
    size_t used = (size_t)early_length;

    if (!early_listener || length > sizeof(early_records) - used)
        return;
    for (size_t index = 0; index < length; ++index)
        early_records[used + index] = message[index];
    early_length = (sig_atomic_t)(used + length);
}

void
ps5log_early_flush(int timeout_ms)
{
    if (!early_listener || listener < 0)
        return;
    uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;
    int fd = -1;

    while (fd < 0) {
        uint64_t now = monotonic_ms();
        struct pollfd incoming = { .fd = listener, .events = POLLIN };
        int ready = now < deadline ?
            poll(&incoming, 1, (int)(deadline - now)) : 0;

        if (ready == 0)
            return;
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        fd = accept(listener, NULL, NULL);
        if (fd < 0 && errno != EINTR && errno != EAGAIN &&
            errno != EWOULDBLOCK)
            return;
    }
    if (nonblocking(fd) != 0 || suppress_sigpipe(fd) != 0) {
        close(fd);
        return;
    }
    size_t sent = 0;
    size_t length = (size_t)early_length;
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    while (sent < length) {
        ssize_t n = send(fd, early_records + sent, length - sent, flags);

        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            uint64_t now = monotonic_ms();
            struct pollfd outgoing = { .fd = fd, .events = POLLOUT };

            if (now < deadline &&
                poll(&outgoing, 1, (int)(deadline - now)) > 0)
                continue;
        }
        break;
    }
    close(fd);
}

int
ps5log_init(const char *name, uint16_t port)
{
    int fd = -1, result;
    pthread_attr_t attributes;
    pthread_t thread;

    pthread_mutex_lock(&lock);
    if (listener >= 0 && (!early_listener || early_port != port)) {
        pthread_mutex_unlock(&lock);
        errno = EALREADY;
        return (-1);
    }
    if (listener < 0) {
        fd = open_listener(port);
        if (fd < 0)
            goto fail;
        listener = fd;
    } else {
        fd = listener;
    }
    snprintf(log_name, sizeof(log_name), "%s",
        name != NULL && *name != '\0' ? name : "lklfb");
    for (char *cursor = log_name; *cursor != '\0'; ++cursor)
        if (*cursor == '\n' || *cursor == '\r')
            *cursor = '_';
    for (size_t index = 0; index < MAX_CLIENTS; ++index) {
        clients[index].fd = -1;
        atomic_store_explicit(&emergency_fds[index], 0,
            memory_order_relaxed);
    }
    result = pthread_attr_init(&attributes);
    if (result != 0) {
        errno = result;
        goto fail;
    }
    result = pthread_attr_setdetachstate(&attributes,
        PTHREAD_CREATE_DETACHED);
    if (result == 0)
        result = pthread_create(&thread, &attributes, serve, NULL);
    pthread_attr_destroy(&attributes);
    if (result != 0) {
        errno = result;
        goto fail;
    }
    early_listener = 0;
    pthread_mutex_unlock(&lock);
    if (early_length != 0)
        ps5log("%.*s", (int)early_length, early_records);
    return (0);

fail: {
    int saved = errno;
    if (fd >= 0)
        close(fd);
    listener = -1;
    early_listener = 0;
    pthread_mutex_unlock(&lock);
    errno = saved;
    return (-1);
}
}
int
ps5log_wait_client(int timeout_ms)
{
    uint64_t started = monotonic_ms();

    if (timeout_ms < 0) {
        errno = EINVAL;
        return (-1);
    }
    for (;;) {
        int connected = 0;

        pthread_mutex_lock(&lock);
        for (size_t index = 0; index < MAX_CLIENTS; ++index)
            if (clients[index].fd >= 0) {
                connected = 1;
                break;
            }
        pthread_mutex_unlock(&lock);
        if (connected)
            return (0);
        if (monotonic_ms() - started >= (uint64_t)timeout_ms) {
            errno = ETIMEDOUT;
            return (-1);
        }
        const struct timespec interval = { .tv_nsec = 10000000 };
        (void)nanosleep(&interval, NULL);
    }
}

void
ps5log_enable_backpressure(void)
{
    pthread_mutex_lock(&lock);
    if (!backpressure_enabled) {
        uint64_t oldest = next_line > RING_LINES ?
            next_line - RING_LINES : 0;

        backpressure_enabled = 1;
        retained_line = oldest;
        for (size_t index = 0; index < MAX_CLIENTS; ++index)
            if (clients[index].fd >= 0)
                skip_overrun(&clients[index], oldest);
        advance_retained_line();
    }
    pthread_mutex_unlock(&lock);
}


uint64_t
ps5log(const char *format, ...)
{
    char message[4096];
    va_list arguments;
    int formatted;
    uint64_t waited = 0;

    va_start(arguments, format);
    formatted = vsnprintf(message, sizeof(message), format, arguments);
    va_end(arguments);
    if (formatted < 0)
        return (0);
    /* The dedicated TCP ring is the log sink. Inherited elfldr stderr can
     * backpressure indefinitely; mirroring to it while holding this mutex
     * would also prevent the TCP server from draining the ring. */
    pthread_mutex_lock(&lock);
    const char *start = message;
    do {
        const char *end = strchr(start, '\n');
        size_t remaining = end != NULL ? (size_t)(end - start) : strlen(start);
        do {
            while (backpressure_enabled &&
                next_line - retained_line >= RING_LINES) {
                uint64_t wait_start = monotonic_ns();
                pthread_cond_wait(&space_available, &lock);
                uint64_t wait_end = monotonic_ns();
                if (wait_end >= wait_start)
                    waited += wait_end - wait_start;
            }
            size_t slot = next_line % RING_LINES;
            int prefix = snprintf(ring[slot], LINE_BYTES,
                "[%" PRIu64 " ms] %s: ", monotonic_ms(), log_name);
            size_t count = LINE_BYTES - (size_t)prefix - 2;

            if (count > remaining)
                count = remaining;
            memcpy(ring[slot] + prefix, start, count);
            lengths[slot] = (size_t)prefix + count + 1;
            ring[slot][lengths[slot] - 1] = '\n';
            ring[slot][lengths[slot]] = '\0';
            next_line++;
            start += count;
            remaining -= count;
        } while (remaining != 0);
        if (end == NULL)
            break;
        start = end + 1;
    } while (*start != '\0');
    pthread_mutex_unlock(&lock);
    return (waited);
}

void
ps5log_flush_wait(int milliseconds)
{
    struct timespec delay;

    if (milliseconds <= 0)
        return;
    pthread_mutex_lock(&lock);
    if (backpressure_enabled) {
        uint64_t target = next_line;
        struct timespec deadline;

        if (clock_gettime(CLOCK_REALTIME, &deadline) == 0) {
            deadline.tv_sec += milliseconds / 1000;
            deadline.tv_nsec += (milliseconds % 1000) * 1000000L;
            if (deadline.tv_nsec >= 1000000000L) {
                deadline.tv_sec++;
                deadline.tv_nsec -= 1000000000L;
            }
            while (retained_line < target) {
                int result = pthread_cond_timedwait(&space_available, &lock,
                    &deadline);
                if (result != 0)
                    break;
            }
        }
        pthread_mutex_unlock(&lock);
        return;
    }
    pthread_mutex_unlock(&lock);
    delay.tv_sec = milliseconds / 1000;
    delay.tv_nsec = (milliseconds % 1000) * 1000000L;
    while (nanosleep(&delay, &delay) != 0 && errno == EINTR)
        ;
}

static int
census_send_bounded(int fd, const char *data, size_t length, uint64_t deadline)
{
    size_t written = 0;
    int flags = 0;

#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    while (written < length) {
        ssize_t sent = send(fd, data + written, length - written, flags);

        if (sent > 0) {
            written += (size_t)sent;
            continue;
        }
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            uint64_t now = monotonic_ms();
            struct pollfd peer = { .fd = fd, .events = POLLOUT };
            int ready = now < deadline ?
                poll(&peer, 1, (int)(deadline - now)) : 0;

            if (ready > 0 || (ready < 0 && errno == EINTR))
                continue;
            if (ready == 0)
                errno = ETIMEDOUT;
        } else if (sent == 0) {
            errno = EPIPE;
        }
        return (-1);
    }
    return (0);
}

int
ps5log_census_write(const char *record, size_t length, int timeout_ms)
{
    uint64_t deadline;
    int failure = 0, connected = 0;

    if (record == NULL || length == 0 || timeout_ms < 0) {
        errno = EINVAL;
        return (-1);
    }
    deadline = monotonic_ms() + (uint64_t)timeout_ms;
    pthread_mutex_lock(&lock);
    for (size_t index = 0; index < MAX_CLIENTS; ++index) {
        struct client *client = &clients[index];

        if (client->fd < 0)
            continue;
        ++connected;
        /* The ring server may have sent only part of a previous line. Finish
         * that line first, or a direct census record would corrupt both. */
        if (client->offset != 0) {
            size_t slot = client->next % RING_LINES;

            if (next_line - client->next > RING_LINES) {
                errno = EOVERFLOW;
            } else if (census_send_bounded(client->fd,
                ring[slot] + client->offset,
                lengths[slot] - client->offset, deadline) == 0) {
                client->next++;
                client->offset = 0;
                advance_retained_line();
            }
            if (client->offset != 0) {
                if (failure == 0)
                    failure = errno;
                disconnect_client(client);
                advance_retained_line();
                continue;
            }
        }
        if (census_send_bounded(client->fd, record, length, deadline) != 0) {
            if (failure == 0)
                failure = errno;
            /* A partial JSON line must not precede a later record. */
            disconnect_client(client);
            advance_retained_line();
        }
    }
    pthread_mutex_unlock(&lock);
    if (!connected || failure != 0) {
        errno = failure != 0 ? failure : ENOTCONN;
        return (-1);
    }
    return (0);
}

void
ps5log_emergency_write(const char *message, size_t length)
{
    if (early_listener) {
        ps5log_early_note(message, length);
        return;
    }
    /* The watchdog must not wait for inherited streams or slow log clients. */
    for (size_t index = 0; index < MAX_CLIENTS; ++index) {
        int fd = atomic_load_explicit(&emergency_fds[index],
            memory_order_acquire) - 1;
        /* Accepted clients already carry O_NONBLOCK; some SDK feature profiles
         * omit the redundant per-send flag. */
        int flags = 0;
#ifdef MSG_DONTWAIT
        flags |= MSG_DONTWAIT;
#endif

        if (fd < 0)
            continue;
#ifdef MSG_NOSIGNAL
        flags |= MSG_NOSIGNAL;
#endif
        (void)send(fd, message, length, flags);
    }
}

void
ps5log_terminal_write(const char *message, size_t length)
{
    if (early_listener) {
        ps5log_early_note(message, length);
        ps5log_early_flush(30000);
        return;
    }
    uint64_t deadline = monotonic_ms() + 1000;
    for (size_t index = 0; index < MAX_CLIENTS; ++index) {
        int fd = atomic_load_explicit(&emergency_fds[index],
            memory_order_acquire) - 1;
        if (fd >= 0)
            (void)census_send_bounded(fd, message, length, deadline);
    }
}
