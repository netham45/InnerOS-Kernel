/*
 * wayland_probe.c - minimal Wayland client over the raw wire protocol (no libwayland): connect, wl_display.get_registry + sync, list the globals.
 * Portable POSIX: runs as a Linux guest process through the socket bridge, and natively on FreeBSD against the same compositor (control).
 *
 *   wayland_probe SOCKET_PATH [--require iface[,iface...]] [--repeat N]
 *
 * One JSON line: {"fixture":"wayland_probe","ok":...,"globals":[{"name":..,"interface":"..","version":..},...],"missing":[..],"rounds":N}.
 * Exit 0 iff the registry round trip worked and every required interface is present.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define MAXG 64

struct global { uint32_t name, version; char iface[64]; };

static int send_all(int fd, const void *b, size_t n)
{
    while (n) {
        ssize_t w = send(fd, b, n, MSG_NOSIGNAL);

        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return -1;
        b = (const char *)b + w;
        n -= (size_t)w;
    }
    return 0;
}

static int recv_exact(int fd, void *b, size_t n)
{
    while (n) {
        struct pollfd p = { fd, POLLIN, 0 };
        ssize_t r;

        if (poll(&p, 1, 8000) <= 0)
            return -2;
        r = recv(fd, b, n, 0);
        if (r < 0 && errno == EINTR)
            continue;
        if (r == 0)
            return -3;
        if (r < 0)
            return -1;
        b = (char *)b + r;
        n -= (size_t)r;
    }
    return 0;
}

static int round_trip(const char *path, struct global *g, int *ng, int *why)
{
    struct sockaddr_un un;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0), done = 0;
    uint32_t req[6] = { 1, (12u << 16) | 1u, 2, 1, (12u << 16) | 0u, 3 };    /* get_registry(id 2), sync(id 3) */

    *ng = 0;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    strncpy(un.sun_path, path, sizeof(un.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&un, sizeof(un)) != 0) {
        *why = errno;
        close(fd);
        return -1;
    }
    if (send_all(fd, req, sizeof(req)) != 0) {
        *why = errno;
        close(fd);
        return -2;
    }
    while (!done) {
        uint32_t h[2], size, op, id;
        uint8_t body[4096];
        int e;

        e = recv_exact(fd, h, 8);
        if (e != 0) {
            *why = -e;
            close(fd);
            return -3;
        }
        id = h[0];
        size = h[1] >> 16;
        op = h[1] & 0xffffu;
        if (size < 8 || size - 8 > sizeof(body)) {
            *why = 1000;
            close(fd);
            return -4;
        }
        if (size > 8 && recv_exact(fd, body, size - 8) != 0) {
            *why = 1001;
            close(fd);
            return -5;
        }
        if (id == 2 && op == 0 && *ng < MAXG) {            /* wl_registry.global(name, interface, version) */
            uint32_t slen;
            struct global *c = &g[*ng];

            memcpy(&c->name, body, 4);
            memcpy(&slen, body + 4, 4);
            if (slen == 0 || slen > sizeof(c->iface) || 12 + ((slen + 3) & ~3u) > size - 8 + 0u) {
                *why = 1002;
                close(fd);
                return -6;
            }
            memcpy(c->iface, body + 8, slen);
            c->iface[slen - 1] = 0;
            memcpy(&c->version, body + 8 + ((slen + 3) & ~3u), 4);
            (*ng)++;
        } else if (id == 3 && op == 0) {                   /* wl_callback.done */
            done = 1;
        } else if (id == 1 && op == 0) {                   /* wl_display.error */
            *why = 2000;
            close(fd);
            return -7;
        }
    }
    close(fd);
    return 0;
}

int main(int argc, char **argv)
{
    const char *path, *require = "";
    int repeat = 1, i, rounds = 0, ng = 0, why = 0, rc = 0, first = 1;
    struct global g[MAXG];
    char missing[512] = "";

    if (argc < 2) {
        fprintf(stderr, "usage: wayland_probe SOCKET [--require a,b] [--repeat N]\n");
        return 2;
    }
    path = argv[1];
    for (i = 2; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--require"))
            require = argv[i + 1];
        else if (!strcmp(argv[i], "--repeat"))
            repeat = atoi(argv[i + 1]);
    }
    signal(SIGPIPE, SIG_IGN);
    for (i = 0; i < repeat; i++) {
        rc = round_trip(path, g, &ng, &why);
        if (rc != 0)
            break;
        rounds++;
    }
    if (rc == 0 && *require) {
        char list[512], *tok, *save = NULL;

        snprintf(list, sizeof(list), "%s", require);
        for (tok = strtok_r(list, ",", &save); tok != NULL; tok = strtok_r(NULL, ",", &save)) {
            int k, found = 0;

            for (k = 0; k < ng; k++)
                if (!strcmp(g[k].iface, tok))
                    found = 1;
            if (!found) {
                strncat(missing, missing[0] ? "," : "", sizeof(missing) - strlen(missing) - 1);
                strncat(missing, tok, sizeof(missing) - strlen(missing) - 1);
            }
        }
    }
    printf("{\"fixture\":\"wayland_probe\",\"ok\":%s,\"rounds\":%d,\"fail\":%d,\"why\":%d,\"missing\":\"%s\",\"globals\":[",
        rc == 0 && !missing[0] ? "true" : "false", rounds, rc, why, missing);
    for (i = 0; i < ng && rc == 0; i++, first = 0)
        printf("%s{\"name\":%u,\"interface\":\"%s\",\"version\":%u}", first ? "" : ",", g[i].name, g[i].iface, g[i].version);
    printf("]}\n");
    return rc == 0 && !missing[0] ? 0 : 1;
}
