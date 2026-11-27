/*
 * bridge_peer.c - the FreeBSD-side stand-in server of the socket bridge tests: a poll()-based AF_UNIX echo server that behaves like a real
 * Wayland/Pulse/vtest server in the ways that matter to the bridge (path in a directory, stale socket file removed at start, SIGTERM unlinks,
 * SIGKILL leaves a stale file behind, many concurrent clients, abrupt per-connection death).  Portable POSIX: runs on FreeBSD 11.x/14.x.
 *
 *   bridge_peer DIR NAME [--die-after BYTES] [--no-unlink-at-exit]
 *
 * NAME may contain one '/' (a subdirectory, e.g. pulse/native), created if missing.  --die-after: a connection is closed abruptly (with
 * unread data) once BYTES have been echoed on it.  SIGUSR1 prints one JSON counter line; SIGTERM/SIGINT unlink the socket and exit 0.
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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define MAXC 256
#define BUFSZ (256 * 1024)

struct conn {
    int fd;
    unsigned char *buf;
    size_t head, tail;                   /* pending echo bytes: [head, tail) */
    int eof;
    unsigned long long echoed;
};

static volatile sig_atomic_t stop, dump;
static unsigned long long accepted, closed, total_bytes, died;

static void on_term(int s) { (void)s; stop = 1; }
static void on_usr1(int s) { (void)s; dump = 1; }

static void drop(struct conn *c)
{
    close(c->fd);
    free(c->buf);
    c->fd = -1;
    closed++;
}

int main(int argc, char **argv)
{
    const char *dir, *name;
    char full[256];
    struct sockaddr_un un;
    struct conn conns[MAXC];
    unsigned long long die_after = 0;
    int lfd, i, unlink_at_exit = 1;
    struct pollfd pf[MAXC + 1];

    if (argc < 3) {
        fprintf(stderr, "usage: bridge_peer DIR NAME [--die-after BYTES] [--no-unlink-at-exit]\n");
        return 2;
    }
    dir = argv[1];
    name = argv[2];
    for (i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--die-after") && i + 1 < argc)
            die_after = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--no-unlink-at-exit"))
            unlink_at_exit = 0;
        else
            return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    signal(SIGUSR1, on_usr1);
    snprintf(full, sizeof(full), "%s/%s", dir, name);
    {
        char sub[256], *slash;

        snprintf(sub, sizeof(sub), "%s", full);
        slash = strrchr(sub, '/');
        if (slash != NULL && slash != sub) {
            *slash = 0;
            mkdir(sub, 0755);
        }
    }
    unlink(full);                                     /* a stale socket from a killed predecessor, like ps5wl's stale-socket recovery */
    lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    strncpy(un.sun_path, full, sizeof(un.sun_path) - 1);
    if (bind(lfd, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(lfd, 64) != 0) {
        perror(full);
        return 1;
    }
    chmod(full, 0666);
    (void)fcntl(lfd, F_SETFL, O_NONBLOCK);
    for (i = 0; i < MAXC; i++)
        conns[i].fd = -1;
    printf("{\"fixture\":\"bridge_peer\",\"event\":\"listening\",\"path\":\"%s\",\"pid\":%d}\n", full, (int)getpid());
    fflush(stdout);
    while (!stop) {
        int n = 0, k, map[MAXC + 1];

        pf[n].fd = lfd;
        pf[n].events = POLLIN;
        map[n++] = -1;
        for (i = 0; i < MAXC; i++) {
            struct conn *c = &conns[i];

            if (c->fd < 0)
                continue;
            pf[n].fd = c->fd;
            pf[n].events = 0;
            if (!c->eof && c->tail < BUFSZ)
                pf[n].events |= POLLIN;
            if (c->tail > c->head)
                pf[n].events |= POLLOUT;
            map[n++] = i;
        }
        if (poll(pf, (nfds_t)n, 500) < 0 && errno != EINTR)
            break;
        if (dump) {
            dump = 0;
            printf("{\"fixture\":\"bridge_peer\",\"event\":\"counters\",\"accepted\":%llu,\"closed\":%llu,\"bytes\":%llu,\"died\":%llu}\n", accepted, closed, total_bytes, died);
            fflush(stdout);
        }
        for (k = 0; k < n; k++) {
            struct conn *c;

            if (map[k] < 0) {
                if (pf[k].revents & POLLIN) {
                    int fd;

                    while ((fd = accept(lfd, NULL, NULL)) >= 0) {
                        for (i = 0; i < MAXC && conns[i].fd >= 0; i++)
                            ;
                        if (i == MAXC) {
                            close(fd);
                            continue;
                        }
                        (void)fcntl(fd, F_SETFL, O_NONBLOCK);
                        conns[i].fd = fd;
                        conns[i].buf = malloc(BUFSZ);
                        conns[i].head = conns[i].tail = 0;
                        conns[i].eof = 0;
                        conns[i].echoed = 0;
                        accepted++;
                    }
                }
                continue;
            }
            c = &conns[map[k]];
            if (pf[k].revents & POLLIN) {
                ssize_t r = read(c->fd, c->buf + c->tail, BUFSZ - c->tail);

                if (r > 0)
                    c->tail += (size_t)r;
                else if (r == 0)
                    c->eof = 1;
                else if (errno != EAGAIN && errno != EINTR) {
                    drop(c);
                    continue;
                }
            } else if (pf[k].revents & (POLLERR | POLLHUP)) {
                if (c->tail == c->head) {
                    drop(c);
                    continue;
                }
            }
            if (c->tail > c->head && (pf[k].revents & POLLOUT)) {
                ssize_t w = write(c->fd, c->buf + c->head, c->tail - c->head);

                if (w > 0) {
                    c->head += (size_t)w;
                    c->echoed += (unsigned long long)w;
                    total_bytes += (unsigned long long)w;
                    if (c->head == c->tail)
                        c->head = c->tail = 0;
                } else if (w < 0 && errno != EAGAIN && errno != EINTR) {
                    drop(c);
                    continue;
                }
            }
            if (die_after != 0 && c->echoed >= die_after) {
                died++;
                drop(c);                                          /* abrupt: possibly with unread/unsent data */
                continue;
            }
            if (c->eof && c->tail == c->head)
                drop(c);                                          /* the client half-closed and everything is echoed */
        }
    }
    for (i = 0; i < MAXC; i++)
        if (conns[i].fd >= 0)
            drop(&conns[i]);
    close(lfd);
    if (unlink_at_exit)
        unlink(full);
    return 0;
}
