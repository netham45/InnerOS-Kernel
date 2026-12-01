/* Built for both the Linux guest and the FreeBSD host by core-port-bind.py. */
#include <arpa/inet.h>
#include <errno.h>
#include <err.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const char *const labels[] = {"tcp4", "udp4", "tcp6", "udp6"};

static socklen_t address(struct sockaddr_storage *sa, unsigned i, unsigned port, int loop)
{
    memset(sa, 0, sizeof(*sa));
    if (i < 2) {
        struct sockaddr_in *a = (void *)sa;
        a->sin_family = AF_INET;
        a->sin_port = htons(port);
        a->sin_addr.s_addr = htonl(loop ? INADDR_LOOPBACK : INADDR_ANY);
        return sizeof(*a);
    }
    struct sockaddr_in6 *a = (void *)sa;
    a->sin6_family = AF_INET6;
    a->sin6_port = htons(port);
    a->sin6_addr = loop ? in6addr_loopback : in6addr_any;
    return sizeof(*a);
}

static int new_socket(unsigned i)
{
    int one = 1;
    int fd = socket(i < 2 ? AF_INET : AF_INET6, i % 2 == 0 ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (fd < 0)
        err(1, "%s socket", labels[i]);
    if (i >= 2 && setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one)))
        err(1, "%s IPV6_V6ONLY", labels[i]);
    return fd;
}

static int bind_port(int fd, unsigned i, unsigned port, int loop)
{
    struct sockaddr_storage sa;
    socklen_t len = address(&sa, i, port, loop);
    return bind(fd, (void *)&sa, len);
}

static int listener(unsigned i, unsigned port, int loop)
{
    int fd = new_socket(i);
    if (bind_port(fd, i, port, loop) || (i % 2 == 0 && listen(fd, 1)))
        err(1, "%s bind/listen %u", labels[i], port);
    return fd;
}

static unsigned assigned(int fd, unsigned i)
{
    struct sockaddr_storage sa;
    socklen_t len = sizeof(sa);
    if (getsockname(fd, (void *)&sa, &len))
        err(1, "%s getsockname", labels[i]);
    return ntohs(i < 2 ? ((struct sockaddr_in *)(void *)&sa)->sin_port :
                         ((struct sockaddr_in6 *)(void *)&sa)->sin6_port);
}

static unsigned parse_port(const char *text)
{
    char *end;
    unsigned long port = strtoul(text, &end, 10);
    if (!port || port > 65535 || *end)
        errx(1, "invalid port: %s", text);
    return (unsigned)port;
}

static void guest_loopback(unsigned i, unsigned port)
{
    struct sockaddr_storage sa;
    socklen_t len = address(&sa, i, port, 1);
    char ch;
    int server = new_socket(i), client = new_socket(i), fd = server;

    if (i < 2)
        ((struct sockaddr_in *)(void *)&sa)->sin_addr.s_addr = htonl(0x7f000035);
    if (bind(server, (void *)&sa, len) || assigned(server, i) != port ||
        (i % 2 == 0 && listen(server, 1)))
        err(1, "%s guest loopback bind/listen %u", labels[i], port);
    if (connect(client, (void *)&sa, len) || send(client, "l", 1, 0) != 1)
        err(1, "%s guest loopback connect/send %u", labels[i], port);
    if (i % 2 == 0 && (fd = accept(server, NULL, NULL)) < 0)
        err(1, "%s guest loopback accept", labels[i]);
    if (recv(fd, &ch, 1, 0) != 1 || ch != 'l')
        errx(1, "%s guest loopback went to the wrong endpoint", labels[i]);
    if (fd != server)
        close(fd);
    close(client);
    close(server);
}

int main(int argc, char **argv)
{
    if (argc < 2)
        errx(1, "expected hold, guest or probe");
    if (argc == 2 && !strcmp(argv[1], "hold")) {
        alarm(90);
        for (unsigned i = 0; i < 4; i++) {
            /* TCP/22 must be free on the prepared VM; v6-only and v4 coexist. */
            int busy = listener(i, 0, 1), free_fd = listener(i, i % 2 == 0 ? 22 : 0, 0);
            printf("%u %u\n", assigned(busy, i), assigned(free_fd, i));
            close(free_fd);
        }
        fflush(stdout);
        pause();
        return 1;
    }
    alarm(20);
    if (argc == 10 && !strcmp(argv[1], "guest")) {
        int sockets[4][2];
        for (unsigned i = 0; i < 4; i++) {
            unsigned busy = parse_port(argv[2 + 2*i]), free_port = parse_port(argv[3 + 2*i]);
            int fd = new_socket(i);
            /* A native loopback bind competes with the guest's wildcard. */
            if (!bind_port(fd, i, busy, 0) || errno != EADDRINUSE)
                errx(1, "%s bind %u: expected EADDRINUSE (errno %d)", labels[i], busy, errno);
            close(fd);
            guest_loopback(i, busy);
            sockets[i][0] = listener(i, free_port, 0);
            sockets[i][1] = listener(i, 0, 1);
            unsigned fixed = assigned(sockets[i][0], i), ephemeral = assigned(sockets[i][1], i);
            if (fixed != free_port || !ephemeral || fixed == ephemeral)
                errx(1, "%s getsockname returned %u and %u", labels[i], fixed, ephemeral);
            printf("{\"port_bind\":\"%s\",\"busy\":%u,\"fixed\":%u,\"ephemeral\":%u}\n",
                   labels[i], busy, fixed, ephemeral);
        }
        fflush(stdout);
        for (unsigned i = 0; i < 4; i++) {
            for (unsigned j = 0; j < 2; j++) {
                char ch = 0;
                int fd = sockets[i][j];
                if (i % 2 == 0 && (fd = accept(fd, NULL, NULL)) < 0)
                    err(1, "%s accept", labels[i]);
                if (recv(fd, &ch, 1, 0) != 1 || ch != 'x')
                    errx(1, "%s received no host traffic at %s port", labels[i], j ? "ephemeral" : "fixed");
                close(fd);
            }
        }
        return 0;
    }
    if (argc == 10 && !strcmp(argv[1], "probe")) {
        for (unsigned i = 0; i < 4; i++) {
            for (unsigned j = 0; j < 2; j++) {
                unsigned port = parse_port(argv[2 + 2*i + j]);
                struct sockaddr_storage sa;
                socklen_t len = address(&sa, i, port, 1);
                int fd = new_socket(i);
                if (connect(fd, (void *)&sa, len) || send(fd, "x", 1, 0) != 1)
                    err(1, "%s native probe of port %u", labels[i], port);
                close(fd);
            }
        }
        return 0;
    }
    errx(1, "invalid mode or number of arguments");
}
