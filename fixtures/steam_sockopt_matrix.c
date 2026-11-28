/*
 * steam_sockopt_matrix.c - socket-API parity matrix: every setsockopt/getsockopt/ioctl/connect behaviour a Steam-like client (libcurl + Valve's own socket code + Chromium)
 * plausibly uses, as one line per case: `M|<name>|rc=<ret> errno=<n> [extra]`.  Run natively on a reference Linux and in the guest (host sockets), then diff the two outputs
 * (scripts/steam_sockopt_diff.py): every line that differs is a place where the guest answers differently from stock Linux.  Loopback only; nothing leaves the machine.
 * Environment-dependent lines (global IPv6 routing, device names) are tagged `env:`; the diff script reports them separately.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <grp.h>
#include <unistd.h>

#ifndef SO_BUSY_POLL
#define SO_BUSY_POLL 46
#endif
#ifndef SO_INCOMING_CPU
#define SO_INCOMING_CPU 49
#endif
#ifndef SO_ZEROCOPY
#define SO_ZEROCOPY 60
#endif
#ifndef SO_MAX_PACING_RATE
#define SO_MAX_PACING_RATE 47
#endif
#ifndef TCP_FASTOPEN_CONNECT
#define TCP_FASTOPEN_CONNECT 30
#endif
#ifndef TCP_INQ
#define TCP_INQ 36
#endif
#ifndef IP_BIND_ADDRESS_NO_PORT
#define IP_BIND_ADDRESS_NO_PORT 24
#endif
#ifndef IP_RECVFRAGSIZE
#define IP_RECVFRAGSIZE 25
#endif
#ifndef IPV6_AUTOFLOWLABEL
#define IPV6_AUTOFLOWLABEL 70
#endif
#ifndef IPV6_ADDR_PREFERENCES
#define IPV6_ADDR_PREFERENCES 72
#endif
#ifndef IPV6_FREEBIND
#define IPV6_FREEBIND 78
#endif
#ifndef SIOCOUTQNSD
#define SIOCOUTQNSD 0x894B
#endif

static void line(const char *name, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void line(const char *name, const char *fmt, ...)
{
    char b[300];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    printf("M|%s|%s\n", name, b);
}

static int mk(int fam, int type) { return socket(fam, type, 0); }

struct opt { const char *name; int level, opt; };

#define O(l, n) { #l "." #n, l, n }
static const struct opt SOCK_OPTS[] = {
    O(SOL_SOCKET, SO_DEBUG), O(SOL_SOCKET, SO_REUSEADDR), O(SOL_SOCKET, SO_REUSEPORT), O(SOL_SOCKET, SO_KEEPALIVE), O(SOL_SOCKET, SO_BROADCAST), O(SOL_SOCKET, SO_SNDBUF),
    O(SOL_SOCKET, SO_RCVBUF), O(SOL_SOCKET, SO_SNDBUFFORCE), O(SOL_SOCKET, SO_RCVBUFFORCE), O(SOL_SOCKET, SO_PRIORITY), O(SOL_SOCKET, SO_MARK), O(SOL_SOCKET, SO_RCVLOWAT),
    O(SOL_SOCKET, SO_SNDLOWAT), O(SOL_SOCKET, SO_TIMESTAMP), O(SOL_SOCKET, SO_TIMESTAMPNS), O(SOL_SOCKET, SO_OOBINLINE), O(SOL_SOCKET, SO_NO_CHECK), O(SOL_SOCKET, SO_DONTROUTE),
    O(SOL_SOCKET, SO_PASSCRED), O(SOL_SOCKET, SO_BUSY_POLL), O(SOL_SOCKET, SO_INCOMING_CPU), O(SOL_SOCKET, SO_ZEROCOPY), O(SOL_SOCKET, SO_RXQ_OVFL), O(SOL_SOCKET, SO_MAX_PACING_RATE),
    O(SOL_SOCKET, SO_TYPE), O(SOL_SOCKET, SO_ERROR), O(SOL_SOCKET, SO_ACCEPTCONN), O(SOL_SOCKET, SO_DOMAIN), O(SOL_SOCKET, SO_PROTOCOL), O(SOL_SOCKET, SO_LOCK_FILTER),
    O(SOL_SOCKET, SO_SELECT_ERR_QUEUE), O(SOL_SOCKET, SO_PEEK_OFF), O(SOL_SOCKET, SO_PEERCRED), O(SOL_SOCKET, SO_PEERSEC), O(SOL_SOCKET, SO_TIMESTAMPING),
};
static const struct opt TCP_OPTS[] = {
    O(IPPROTO_TCP, TCP_NODELAY), O(IPPROTO_TCP, TCP_MAXSEG), O(IPPROTO_TCP, TCP_CORK), O(IPPROTO_TCP, TCP_KEEPIDLE), O(IPPROTO_TCP, TCP_KEEPINTVL), O(IPPROTO_TCP, TCP_KEEPCNT),
    O(IPPROTO_TCP, TCP_SYNCNT), O(IPPROTO_TCP, TCP_LINGER2), O(IPPROTO_TCP, TCP_DEFER_ACCEPT), O(IPPROTO_TCP, TCP_WINDOW_CLAMP), O(IPPROTO_TCP, TCP_QUICKACK),
    O(IPPROTO_TCP, TCP_THIN_LINEAR_TIMEOUTS), O(IPPROTO_TCP, TCP_THIN_DUPACK), O(IPPROTO_TCP, TCP_USER_TIMEOUT), O(IPPROTO_TCP, TCP_FASTOPEN), O(IPPROTO_TCP, TCP_TIMESTAMP),
    O(IPPROTO_TCP, TCP_NOTSENT_LOWAT), O(IPPROTO_TCP, TCP_FASTOPEN_CONNECT), O(IPPROTO_TCP, TCP_INQ), O(IPPROTO_TCP, TCP_SAVE_SYN), O(IPPROTO_TCP, TCP_CC_INFO),
};
static const struct opt IP_OPTS[] = {
    O(IPPROTO_IP, IP_TOS), O(IPPROTO_IP, IP_TTL), O(IPPROTO_IP, IP_HDRINCL), O(IPPROTO_IP, IP_RECVOPTS), O(IPPROTO_IP, IP_RETOPTS), O(IPPROTO_IP, IP_PKTINFO), O(IPPROTO_IP, IP_MTU_DISCOVER),
    O(IPPROTO_IP, IP_RECVERR), O(IPPROTO_IP, IP_RECVTTL), O(IPPROTO_IP, IP_RECVTOS), O(IPPROTO_IP, IP_FREEBIND), O(IPPROTO_IP, IP_TRANSPARENT), O(IPPROTO_IP, IP_MINTTL),
    O(IPPROTO_IP, IP_NODEFRAG), O(IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT), O(IPPROTO_IP, IP_RECVORIGDSTADDR), O(IPPROTO_IP, IP_MULTICAST_TTL), O(IPPROTO_IP, IP_MULTICAST_LOOP),
    O(IPPROTO_IP, IP_RECVFRAGSIZE), O(IPPROTO_IP, IP_MTU), O(IPPROTO_IP, IP_MULTICAST_ALL), O(IPPROTO_IP, IP_UNICAST_IF), O(IPPROTO_IP, IP_CHECKSUM), O(IPPROTO_IP, IP_PASSSEC),
};
static const struct opt IP6_OPTS[] = {
    O(IPPROTO_IPV6, IPV6_V6ONLY), O(IPPROTO_IPV6, IPV6_UNICAST_HOPS), O(IPPROTO_IPV6, IPV6_RECVPKTINFO), O(IPPROTO_IPV6, IPV6_RECVHOPLIMIT), O(IPPROTO_IPV6, IPV6_RECVERR),
    O(IPPROTO_IPV6, IPV6_MTU_DISCOVER), O(IPPROTO_IPV6, IPV6_TCLASS), O(IPPROTO_IPV6, IPV6_RECVTCLASS), O(IPPROTO_IPV6, IPV6_DONTFRAG), O(IPPROTO_IPV6, IPV6_MULTICAST_HOPS),
    O(IPPROTO_IPV6, IPV6_MULTICAST_LOOP), O(IPPROTO_IPV6, IPV6_AUTOFLOWLABEL), O(IPPROTO_IPV6, IPV6_MTU), O(IPPROTO_IPV6, IPV6_ADDR_PREFERENCES), O(IPPROTO_IPV6, IPV6_FREEBIND),
    O(IPPROTO_IPV6, IPV6_RECVORIGDSTADDR), O(IPPROTO_IPV6, IPV6_RECVRTHDR), O(IPPROTO_IPV6, IPV6_RECVHOPOPTS), O(IPPROTO_IPV6, IPV6_RECVDSTOPTS), O(IPPROTO_IPV6, IPV6_2292PKTINFO),
};

static void opt_row(const char *kind, int fam, int type, const struct opt *o)
{
    char name[120];
    int fd, v = 1, r, e;
    socklen_t l = sizeof(v);

    fd = mk(fam, type);
    if (fd < 0) {
        snprintf(name, sizeof(name), "%s.%s.%s", kind, o->name, "set");
        line(name, "socket errno=%d", errno);
        return;
    }
    snprintf(name, sizeof(name), "%s.%s.set1", kind, o->name);
    r = setsockopt(fd, o->level, o->opt, &v, sizeof(v)); e = r < 0 ? errno : 0;
    line(name, "rc=%d errno=%d", r, e);
    snprintf(name, sizeof(name), "%s.%s.get", kind, o->name);
    v = -7; l = sizeof(v);
    r = getsockopt(fd, o->level, o->opt, &v, &l); e = r < 0 ? errno : 0;
    line(name, "rc=%d errno=%d len=%u", r, e, r == 0 ? l : 0);
    close(fd);
}

static void opt_matrix(void)
{
    static const struct { const char *kind; int fam, type; } socks[] = {
        { "t4", AF_INET, SOCK_STREAM }, { "u4", AF_INET, SOCK_DGRAM }, { "t6", AF_INET6, SOCK_STREAM }, { "u6", AF_INET6, SOCK_DGRAM },
    };
    unsigned s, i;

    for (s = 0; s < 4; s++) {
        for (i = 0; i < sizeof(SOCK_OPTS) / sizeof(SOCK_OPTS[0]); i++) opt_row(socks[s].kind, socks[s].fam, socks[s].type, &SOCK_OPTS[i]);
        if (socks[s].type == SOCK_STREAM)
            for (i = 0; i < sizeof(TCP_OPTS) / sizeof(TCP_OPTS[0]); i++) opt_row(socks[s].kind, socks[s].fam, socks[s].type, &TCP_OPTS[i]);
        for (i = 0; i < sizeof(IP_OPTS) / sizeof(IP_OPTS[0]); i++) opt_row(socks[s].kind, socks[s].fam, socks[s].type, &IP_OPTS[i]);
        for (i = 0; i < sizeof(IP6_OPTS) / sizeof(IP6_OPTS[0]); i++) opt_row(socks[s].kind, socks[s].fam, socks[s].type, &IP6_OPTS[i]);
    }
}

static void special_opts(void)
{
    int fd = mk(AF_INET, SOCK_STREAM), r, e;
    char cc[16] = "cubic";
    struct timeval tv = { 1, 0 };
    struct linger lg = { 1, 0 };
    struct ifreq ifr;
    char dev[IFNAMSIZ];
    socklen_t l;
    int v;

    r = setsockopt(fd, IPPROTO_TCP, TCP_CONGESTION, cc, 5); e = r < 0 ? errno : 0; line("t4.TCP_CONGESTION.cubic", "rc=%d errno=%d", r, e);
    l = sizeof(cc); r = getsockopt(fd, IPPROTO_TCP, TCP_CONGESTION, cc, &l); e = r < 0 ? errno : 0; line("t4.TCP_CONGESTION.get", "rc=%d errno=%d", r, e);
    r = setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)); e = r < 0 ? errno : 0; line("t4.SO_RCVTIMEO", "rc=%d errno=%d", r, e);
    r = setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)); e = r < 0 ? errno : 0; line("t4.SO_SNDTIMEO", "rc=%d errno=%d", r, e);
    r = setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)); e = r < 0 ? errno : 0; line("t4.SO_LINGER.1_0", "rc=%d errno=%d", r, e);
    lg.l_linger = 5;
    r = setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)); e = r < 0 ? errno : 0; line("t4.SO_LINGER.1_5", "rc=%d errno=%d", r, e);
    strcpy(dev, "lo");
    r = setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev, 2); e = r < 0 ? errno : 0; line("t4.SO_BINDTODEVICE.lo", "rc=%d errno=%d", r, e);
    l = sizeof(dev); r = getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev, &l); e = r < 0 ? errno : 0; line("t4.SO_BINDTODEVICE.get", "rc=%d errno=%d", r, e);
    strcpy(dev, "nonexist0");
    r = setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev, 9); e = r < 0 ? errno : 0; line("t4.SO_BINDTODEVICE.nonexist", "rc=%d errno=%d", r, e);
    memset(&ifr, 0, sizeof(ifr)); strcpy(ifr.ifr_name, "lo");
    r = setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, &ifr, sizeof(ifr)); e = r < 0 ? errno : 0; line("t4.SO_BINDTOIFINDEX", "rc=%d errno=%d", r, e);
    v = 0;
    r = setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &(int){ 6 }, sizeof(int)); e = r < 0 ? errno : 0; line("t4.SO_PRIORITY.6", "rc=%d errno=%d", r, e);
    r = setsockopt(fd, IPPROTO_IP, IP_TOS, &(int){ 0x10 }, sizeof(int)); e = r < 0 ? errno : 0; line("t4.IP_TOS.0x10", "rc=%d errno=%d", r, e);
    v = -1; l = sizeof(v); r = getsockopt(fd, IPPROTO_IP, IP_TOS, &v, &l); e = r < 0 ? errno : 0; line("t4.IP_TOS.get", "rc=%d errno=%d val=%d", r, e, v);
    r = setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &(int){ 60 }, sizeof(int)); e = r < 0 ? errno : 0; line("t4.TCP_KEEPIDLE.60", "rc=%d errno=%d", r, e);
    v = -1; l = sizeof(v); r = getsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &v, &l); e = r < 0 ? errno : 0; line("t4.TCP_KEEPIDLE.get", "rc=%d errno=%d val=%d", r, e, v);
    r = setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &(int){ 30000 }, sizeof(int)); e = r < 0 ? errno : 0; line("t4.TCP_USER_TIMEOUT.30000", "rc=%d errno=%d", r, e);
    r = setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &(int){ 1 }, sizeof(int)); e = r < 0 ? errno : 0; line("t4.TCP_NODELAY.1", "rc=%d errno=%d", r, e);
    v = -1; l = sizeof(v); r = getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &v, &l); e = r < 0 ? errno : 0; line("t4.TCP_NODELAY.get", "rc=%d errno=%d val=%d", r, e, v);
    r = setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &(int){ 1 }, 1); e = r < 0 ? errno : 0; line("t4.TCP_NODELAY.len1", "rc=%d errno=%d", r, e);
    r = setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &(char){ 1 }, 1); e = r < 0 ? errno : 0; line("t4.SO_KEEPALIVE.len1", "rc=%d errno=%d", r, e);
    close(fd);
    fd = mk(AF_INET, SOCK_STREAM);
    r = setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &(int){ 1 << 20 }, sizeof(int)); v = 0; l = sizeof(v);
    getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &v, &l); line("t4.SO_SNDBUF.1M.get", "rc=%d val=%d", r, v);
    r = setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &(int){ 4096 }, sizeof(int)); v = 0; l = sizeof(v);
    getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &v, &l); line("t4.SO_RCVBUF.4096.get", "rc=%d val=%d", r, v);
    close(fd);
    fd = mk(AF_INET6, SOCK_STREAM);
    v = -1; l = sizeof(v); r = getsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v, &l); e = r < 0 ? errno : 0; line("t6.V6ONLY.default", "rc=%d errno=%d val=%d", r, e, v);
    close(fd);
}

static void ioctls(void)
{
    static const struct { const char *name; unsigned long cmd; } cmds[] = {
        { "FIONREAD", FIONREAD }, { "SIOCOUTQ", 0x5411 }, { "SIOCOUTQNSD", SIOCOUTQNSD }, { "SIOCATMARK", 0x8905 }, { "SIOCGSTAMP", 0x8906 }, { "SIOCGSTAMPNS", 0x8907 },
    };
    static const char *kinds[] = { "t4", "u4", "t6" };
    unsigned i, k;

    for (k = 0; k < 3; k++)
        for (i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
            int fd = mk(k == 2 ? AF_INET6 : AF_INET, k == 1 ? SOCK_DGRAM : SOCK_STREAM), r, e;
            char buf[64] = { 0 };
            char nm[60];

            r = ioctl(fd, cmds[i].cmd, buf); e = r < 0 ? errno : 0;
            snprintf(nm, sizeof(nm), "%s.ioctl.%s", kinds[k], cmds[i].name);
            line(nm, "rc=%d errno=%d", r, e);
            close(fd);
        }
    {
        int fd = mk(AF_INET, SOCK_DGRAM), r, e;
        struct ifreq ifr;
        char conf[512];
        struct ifconf ic = { sizeof(conf), { conf } };

        memset(&ifr, 0, sizeof(ifr)); strcpy(ifr.ifr_name, "lo");
        r = ioctl(fd, SIOCGIFINDEX, &ifr); e = r < 0 ? errno : 0; line("u4.ioctl.SIOCGIFINDEX.lo", "rc=%d errno=%d idx=%d", r, e, r == 0 ? ifr.ifr_ifindex : 0);
        r = ioctl(fd, SIOCGIFFLAGS, &ifr); e = r < 0 ? errno : 0; line("u4.ioctl.SIOCGIFFLAGS.lo", "rc=%d errno=%d up=%d", r, e, r == 0 ? !!(ifr.ifr_flags & IFF_UP) : -1);
        r = ioctl(fd, SIOCGIFMTU, &ifr); e = r < 0 ? errno : 0; line("u4.ioctl.SIOCGIFMTU.lo", "rc=%d errno=%d", r, e);
        r = ioctl(fd, SIOCGIFADDR, &ifr); e = r < 0 ? errno : 0; line("u4.ioctl.SIOCGIFADDR.lo", "rc=%d errno=%d", r, e);
        r = ioctl(fd, SIOCGIFHWADDR, &ifr); e = r < 0 ? errno : 0; line("u4.ioctl.SIOCGIFHWADDR.lo", "rc=%d errno=%d", r, e);
        r = ioctl(fd, SIOCGIFCONF, &ic); e = r < 0 ? errno : 0; line("u4.ioctl.SIOCGIFCONF", "rc=%d errno=%d nonzero=%d", r, e, r == 0 && ic.ifc_len > 0);
        r = ioctl(fd, FIONBIO, &(int){ 1 }); e = r < 0 ? errno : 0; line("u4.ioctl.FIONBIO", "rc=%d errno=%d", r, e);
        r = fcntl(fd, F_GETFL); line("u4.fcntl.getfl_nonblock", "rc=%d nonblock=%d", r, r >= 0 ? !!(r & O_NONBLOCK) : -1);
        close(fd);
    }
}

static int listener(int fam, int port_out[1], const char *addr)
{
    int fd = mk(fam, SOCK_STREAM);
    struct sockaddr_storage ss;
    socklen_t sl;

    memset(&ss, 0, sizeof(ss));
    if (fam == AF_INET) {
        struct sockaddr_in *a = (void *)&ss;
        a->sin_family = AF_INET; inet_pton(AF_INET, addr, &a->sin_addr); sl = sizeof(*a);
    } else {
        struct sockaddr_in6 *a = (void *)&ss;
        a->sin6_family = AF_INET6; inet_pton(AF_INET6, addr, &a->sin6_addr); sl = sizeof(*a);
    }
    if (bind(fd, (void *)&ss, sl) != 0 || listen(fd, 16) != 0) { close(fd); return -1; }
    getsockname(fd, (void *)&ss, &sl);
    port_out[0] = ntohs(fam == AF_INET ? ((struct sockaddr_in *)&ss)->sin_port : ((struct sockaddr_in6 *)&ss)->sin6_port);
    return fd;
}

static int nb_connect(int fam, const char *addr, int port, const char *tag, int wait_ms, int *fd_out)
{
    int fd = mk(fam, SOCK_STREAM | SOCK_NONBLOCK), r, e;
    struct sockaddr_storage ss;
    socklen_t sl;
    char nm[80];
    struct pollfd p;
    int so = -1;
    socklen_t l = sizeof(so);
    struct sockaddr_storage peer;
    socklen_t pl = sizeof(peer);

    memset(&ss, 0, sizeof(ss));
    if (fam == AF_INET) {
        struct sockaddr_in *a = (void *)&ss;
        a->sin_family = AF_INET; a->sin_port = htons(port); inet_pton(AF_INET, addr, &a->sin_addr); sl = sizeof(*a);
    } else {
        struct sockaddr_in6 *a = (void *)&ss;
        a->sin6_family = AF_INET6; a->sin6_port = htons(port); inet_pton(AF_INET6, addr, &a->sin6_addr); sl = sizeof(*a);
    }
    r = connect(fd, (void *)&ss, sl); e = r < 0 ? errno : 0;
    snprintf(nm, sizeof(nm), "%s.connect", tag); line(nm, "rc=%d errno=%d", r, e);
    r = getpeername(fd, (void *)&peer, &pl); e = r < 0 ? errno : 0;
    snprintf(nm, sizeof(nm), "%s.getpeername_before_poll", tag); line(nm, "rc=%d errno=%d", r, e);
    p.fd = fd; p.events = POLLOUT; p.revents = 0;
    r = poll(&p, 1, wait_ms);
    snprintf(nm, sizeof(nm), "%s.poll_out", tag); line(nm, "rc=%d revents=0x%x", r, p.revents);
    r = getsockopt(fd, SOL_SOCKET, SO_ERROR, &so, &l);
    snprintf(nm, sizeof(nm), "%s.so_error", tag); line(nm, "rc=%d val=%d", r, so);
    pl = sizeof(peer);
    r = getpeername(fd, (void *)&peer, &pl); e = r < 0 ? errno : 0;
    snprintf(nm, sizeof(nm), "%s.getpeername_after_poll", tag); line(nm, "rc=%d errno=%d", r, e);
    if (fd_out) *fd_out = fd; else close(fd);
    return 0;
}

static void connects(void)
{
    int port[1], lfd, cfd = -1, r, e;
    char buf[8];

    lfd = listener(AF_INET, port, "127.0.0.1");
    nb_connect(AF_INET, "127.0.0.1", port[0], "c.v4_listener", 500, &cfd);
    r = send(cfd, "x", 1, MSG_NOSIGNAL); e = r < 0 ? errno : 0; line("c.v4_listener.send_after", "rc=%d errno=%d", r, e);
    r = shutdown(cfd, SHUT_WR); e = r < 0 ? errno : 0; line("c.v4_listener.shutdown_wr", "rc=%d errno=%d", r, e);
    r = recv(cfd, buf, sizeof(buf), 0); e = r < 0 ? errno : 0; line("c.v4_listener.recv_after_shutdown", "rc=%d errno=%d", r, e);
    close(cfd);
    {   /* send before any poll on a non-blocking connect */
        int fd = mk(AF_INET, SOCK_STREAM | SOCK_NONBLOCK);
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port[0]) };

        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        r = connect(fd, (void *)&a, sizeof(a)); e = r < 0 ? errno : 0; line("c.v4_send_before_poll.connect", "rc=%d errno=%d", r, e);
        r = send(fd, "x", 1, MSG_NOSIGNAL); e = r < 0 ? errno : 0; line("c.v4_send_before_poll.send", "rc=%d errno=%d", r, e);
        usleep(50000);
        r = send(fd, "x", 1, MSG_NOSIGNAL); e = r < 0 ? errno : 0; line("c.v4_send_before_poll.send2", "rc=%d errno=%d", r, e);
        close(fd);
    }
    close(lfd);
    nb_connect(AF_INET, "127.0.0.1", 1, "c.v4_refused", 1000, NULL);
    lfd = listener(AF_INET, port, "127.0.0.1");
    nb_connect(AF_INET6, "::ffff:127.0.0.1", port[0], "c.v6sock_v4mapped", 500, NULL);
    {
        int fd = mk(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK);
        struct sockaddr_in6 a = { .sin6_family = AF_INET6, .sin6_port = htons(port[0]) };

        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &(int){ 0 }, sizeof(int));
        inet_pton(AF_INET6, "::ffff:127.0.0.1", &a.sin6_addr);
        r = connect(fd, (void *)&a, sizeof(a)); e = r < 0 ? errno : 0; line("c.v6sock_v4mapped_v6only0.connect", "rc=%d errno=%d", r, e);
        close(fd);
    }
    {   /* AF_INET socket, AF_INET6 address; AF_INET6 socket, AF_INET address */
        int fd = mk(AF_INET, SOCK_STREAM);
        struct sockaddr_in6 a6 = { .sin6_family = AF_INET6, .sin6_port = htons(port[0]) };
        struct sockaddr_in a4 = { .sin_family = AF_INET, .sin_port = htons(port[0]) };

        inet_pton(AF_INET6, "::1", &a6.sin6_addr); inet_pton(AF_INET, "127.0.0.1", &a4.sin_addr);
        r = connect(fd, (void *)&a6, sizeof(a6)); e = r < 0 ? errno : 0; line("c.v4sock_v6addr.connect", "rc=%d errno=%d", r, e);
        close(fd);
        fd = mk(AF_INET6, SOCK_STREAM);
        r = connect(fd, (void *)&a4, sizeof(a4)); e = r < 0 ? errno : 0; line("c.v6sock_v4addr.connect", "rc=%d errno=%d", r, e);
        close(fd);
    }
    close(lfd);
    /* env: global IPv6 destination with and without a route */
    nb_connect(AF_INET6, "2001:db8::1", 80, "env.c.v6_global", 1500, NULL);
    nb_connect(AF_INET6, "2606:4700:4700::1111", 443, "env.c.v6_cloudflare_nonblock", 1500, NULL);
    {
        int fd = mk(AF_INET6, SOCK_DGRAM), r2, e2;
        struct sockaddr_in6 a = { .sin6_family = AF_INET6, .sin6_port = htons(53) };

        inet_pton(AF_INET6, "2001:4860:4860::8888", &a.sin6_addr);
        r2 = connect(fd, (void *)&a, sizeof(a)); e2 = r2 < 0 ? errno : 0;
        line("env.c.v6_udp_connect_global", "rc=%d errno=%d", r2, e2);      /* glibc getaddrinfo's destination-sort probe */
        close(fd);
    }
}

static void creation(void)
{
    int fd;

    fd = socket(AF_INET6, SOCK_STREAM, 0); line("s.af_inet6_stream", "rc=%s errno=%d", fd >= 0 ? "fd" : "-1", fd >= 0 ? 0 : errno); if (fd >= 0) close(fd);
    fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0); line("s.stream_nb_cloexec", "rc=%s errno=%d nonblock=%d cloexec=%d", fd >= 0 ? "fd" : "-1", fd >= 0 ? 0 : errno,
        fd >= 0 ? !!(fcntl(fd, F_GETFL) & O_NONBLOCK) : -1, fd >= 0 ? !!(fcntl(fd, F_GETFD) & FD_CLOEXEC) : -1); if (fd >= 0) close(fd);
    fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); line("s.stream_ipproto_tcp", "rc=%s errno=%d", fd >= 0 ? "fd" : "-1", fd >= 0 ? 0 : errno); if (fd >= 0) close(fd);
    fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); line("s.dgram_ipproto_udp", "rc=%s errno=%d", fd >= 0 ? "fd" : "-1", fd >= 0 ? 0 : errno); if (fd >= 0) close(fd);
    fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP); line("s.dgram_icmp", "rc=%s errno=%d", fd >= 0 ? "fd" : "-1", fd >= 0 ? 0 : errno); if (fd >= 0) close(fd);
    fd = socket(AF_INET, SOCK_STREAM, IPPROTO_UDP); line("s.stream_proto_udp", "rc=%s errno=%d", fd >= 0 ? "fd" : "-1", fd >= 0 ? 0 : errno); if (fd >= 0) close(fd);
    fd = socket(AF_INET, SOCK_SEQPACKET, 0); line("s.seqpacket", "rc=%s errno=%d", fd >= 0 ? "fd" : "-1", fd >= 0 ? 0 : errno); if (fd >= 0) close(fd);
    fd = socket(AF_NETLINK, SOCK_RAW, 0); line("s.netlink_route", "rc=%s errno=%d", fd >= 0 ? "fd" : "-1", fd >= 0 ? 0 : errno); if (fd >= 0) close(fd);
    fd = socket(AF_PACKET, SOCK_DGRAM, 0); line("s.af_packet_dgram", "rc=%s errno=%d", fd >= 0 ? "fd" : "-1", fd >= 0 ? 0 : errno); if (fd >= 0) close(fd);
}

static void udp(void)
{
    int a = mk(AF_INET, SOCK_DGRAM), b = mk(AF_INET, SOCK_DGRAM), r, e;
    struct sockaddr_in sa = { .sin_family = AF_INET }, from;
    socklen_t sl = sizeof(sa);
    char buf[64], cbuf[256];
    struct iovec iov = { buf, sizeof(buf) };
    struct msghdr mh;
    struct cmsghdr *c;
    int n = 0, pkt = 0, ttl = 0, tos = 0, ts = 0;

    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    bind(a, (void *)&sa, sizeof(sa)); getsockname(a, (void *)&sa, &sl);
    setsockopt(a, IPPROTO_IP, IP_PKTINFO, &(int){ 1 }, sizeof(int)); setsockopt(a, IPPROTO_IP, IP_RECVTTL, &(int){ 1 }, sizeof(int));
    setsockopt(a, IPPROTO_IP, IP_RECVTOS, &(int){ 1 }, sizeof(int)); setsockopt(a, SOL_SOCKET, SO_TIMESTAMP, &(int){ 1 }, sizeof(int));
    setsockopt(b, IPPROTO_IP, IP_TOS, &(int){ 0x28 }, sizeof(int));
    r = sendto(b, "hello", 5, 0, (void *)&sa, sizeof(sa)); e = r < 0 ? errno : 0; line("u.sendto_loopback", "rc=%d errno=%d", r, e);
    usleep(50000);
    memset(&mh, 0, sizeof(mh)); mh.msg_name = &from; mh.msg_namelen = sizeof(from); mh.msg_iov = &iov; mh.msg_iovlen = 1; mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
    r = recvmsg(a, &mh, 0); e = r < 0 ? errno : 0;
    for (c = CMSG_FIRSTHDR(&mh); r >= 0 && c; c = CMSG_NXTHDR(&mh, c)) {
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) pkt = 1;
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TTL) { ttl = 1; }
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TOS) { tos = 1 + *(unsigned char *)CMSG_DATA(c); }
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_TIMESTAMP) ts = 1;
        n++;
    }
    line("u.recvmsg_cmsgs", "rc=%d errno=%d ncmsg=%d pktinfo=%d ttl=%d tos=%d ts=%d namelen=%u", r, e, n, pkt, ttl, tos, ts, mh.msg_namelen);
    r = setsockopt(b, SOL_SOCKET, SO_BROADCAST, &(int){ 1 }, sizeof(int)); e = r < 0 ? errno : 0; line("u.so_broadcast_set", "rc=%d errno=%d", r, e);
    {
        struct sockaddr_in bc = { .sin_family = AF_INET, .sin_port = htons(9) };

        inet_pton(AF_INET, "255.255.255.255", &bc.sin_addr);
        r = sendto(b, "x", 1, MSG_DONTWAIT, (void *)&bc, sizeof(bc)); e = r < 0 ? errno : 0; line("env.u.sendto_limited_broadcast", "rc=%d errno=%d", r, e);
        close(b); b = mk(AF_INET, SOCK_DGRAM);
        r = sendto(b, "x", 1, MSG_DONTWAIT, (void *)&bc, sizeof(bc)); e = r < 0 ? errno : 0; line("u.sendto_broadcast_without_so_broadcast", "rc=%d errno=%d", r, e);
    }
    {   /* connected UDP: connect, getsockname source selection, send, SO_ERROR, recv with nothing */
        struct sockaddr_in me;
        socklen_t ml = sizeof(me);

        r = connect(b, (void *)&sa, sizeof(sa)); e = r < 0 ? errno : 0; line("u.connect_loopback", "rc=%d errno=%d", r, e);
        r = getsockname(b, (void *)&me, &ml); e = r < 0 ? errno : 0; line("u.getsockname_after_connect", "rc=%d errno=%d addr=%08x", r, e, r == 0 ? ntohl(me.sin_addr.s_addr) : 0);
        r = recv(b, buf, sizeof(buf), MSG_DONTWAIT); e = r < 0 ? errno : 0; line("u.recv_empty_dontwait", "rc=%d errno=%d", r, e);
        r = send(b, "x", 1, MSG_NOSIGNAL); e = r < 0 ? errno : 0; line("u.send_connected", "rc=%d errno=%d", r, e);
    }
    close(a); close(b);
    {   /* UDP to a closed loopback port: ICMP port unreachable -> ECONNREFUSED on a connected socket */
        int fd = mk(AF_INET, SOCK_DGRAM);
        struct sockaddr_in z = { .sin_family = AF_INET, .sin_port = htons(1) };

        inet_pton(AF_INET, "127.0.0.1", &z.sin_addr);
        connect(fd, (void *)&z, sizeof(z));
        send(fd, "x", 1, 0); usleep(100000);
        r = recv(fd, buf, sizeof(buf), MSG_DONTWAIT); e = r < 0 ? errno : 0; line("u.connected_closed_port.recv", "rc=%d errno=%d", r, e);
        close(fd);
    }
}

static void epolls(void)
{
    int port[1], lfd = listener(AF_INET, port, "127.0.0.1"), ep = epoll_create1(0), fd = mk(AF_INET, SOCK_STREAM | SOCK_NONBLOCK), r, e;
    struct epoll_event ev = { .events = EPOLLOUT | EPOLLIN | EPOLLET | EPOLLRDHUP | EPOLLERR | EPOLLHUP }, out[4];
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port[0]) };

    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    ev.data.fd = fd;
    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
    r = connect(fd, (void *)&a, sizeof(a)); e = r < 0 ? errno : 0; line("e.connect", "rc=%d errno=%d", r, e);
    r = epoll_wait(ep, out, 4, 500); line("e.wait_after_connect", "rc=%d ev=0x%x", r, r > 0 ? out[0].events : 0);
    r = epoll_wait(ep, out, 4, 100); line("e.wait_again_et", "rc=%d", r);
    {
        int cfd = accept(lfd, NULL, NULL);

        close(cfd);
    }
    usleep(50000);
    r = epoll_wait(ep, out, 4, 500); line("e.wait_after_peer_close", "rc=%d ev=0x%x", r, r > 0 ? out[0].events : 0);
    close(fd); close(ep); close(lfd);
    {   /* failed connect seen through epoll */
        int ep2 = epoll_create1(0), f2 = mk(AF_INET, SOCK_STREAM | SOCK_NONBLOCK);
        struct sockaddr_in z = { .sin_family = AF_INET, .sin_port = htons(1) };

        inet_pton(AF_INET, "127.0.0.1", &z.sin_addr);
        ev.data.fd = f2; epoll_ctl(ep2, EPOLL_CTL_ADD, f2, &ev);
        r = connect(f2, (void *)&z, sizeof(z)); e = r < 0 ? errno : 0; line("e.refused.connect", "rc=%d errno=%d", r, e);
        r = epoll_wait(ep2, out, 4, 500); line("e.refused.wait", "rc=%d ev=0x%x", r, r > 0 ? out[0].events : 0);
        {
            int so = 0;
            socklen_t l = sizeof(so);

            getsockopt(f2, SOL_SOCKET, SO_ERROR, &so, &l); line("e.refused.so_error", "val=%d", so);
        }
        close(f2); close(ep2);
    }
}

/* A socket that is polled / put in an epoll set BEFORE connect() (Valve's and many event loops register the fd at creation): Linux reports POLLOUT|POLLHUP for it and leaves SO_ERROR 0. */
static void prepoll(void)
{
    static const struct { const char *tag; int mode; } modes[] = { { "poll", 0 }, { "select", 1 }, { "epoll_in", 2 }, { "epoll_all", 3 } };
    int port[1], lfd = listener(AF_INET, port, "127.0.0.1"), m;

    for (m = 0; m < 4; m++) {
        int fd = mk(AF_INET, SOCK_STREAM | SOCK_NONBLOCK), r, e, so = -1, ep = -1;
        socklen_t l = sizeof(so);
        char nm[80];
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port[0]) };
        struct pollfd p;

        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (modes[m].mode == 0) {
            p.fd = fd; p.events = POLLIN | POLLOUT; p.revents = 0;
            r = poll(&p, 1, 0); snprintf(nm, sizeof(nm), "p.%s.before_connect", modes[m].tag); line(nm, "rc=%d revents=0x%x", r, p.revents);
        } else if (modes[m].mode == 1) {
            fd_set rf, wf, ef;
            struct timeval tv = { 0, 0 };

            FD_ZERO(&rf); FD_ZERO(&wf); FD_ZERO(&ef); FD_SET(fd, &rf); FD_SET(fd, &wf); FD_SET(fd, &ef);
            r = select(fd + 1, &rf, &wf, &ef, &tv); snprintf(nm, sizeof(nm), "p.%s.before_connect", modes[m].tag);
            line(nm, "rc=%d r=%d w=%d x=%d", r, FD_ISSET(fd, &rf), FD_ISSET(fd, &wf), FD_ISSET(fd, &ef));
        } else {
            struct epoll_event ev = { .events = modes[m].mode == 2 ? EPOLLIN : (EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET) }, out[2];

            ep = epoll_create1(0); ev.data.fd = fd; epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
            r = epoll_wait(ep, out, 2, 0); snprintf(nm, sizeof(nm), "p.%s.before_connect", modes[m].tag); line(nm, "rc=%d ev=0x%x", r, r > 0 ? out[0].events : 0);
        }
        r = getsockopt(fd, SOL_SOCKET, SO_ERROR, &so, &l); snprintf(nm, sizeof(nm), "p.%s.so_error_before_connect", modes[m].tag); line(nm, "rc=%d val=%d", r, so);
        r = connect(fd, (void *)&a, sizeof(a)); e = r < 0 ? errno : 0; snprintf(nm, sizeof(nm), "p.%s.connect", modes[m].tag); line(nm, "rc=%d errno=%d", r, e);
        p.fd = fd; p.events = POLLOUT; p.revents = 0;
        r = poll(&p, 1, 500); snprintf(nm, sizeof(nm), "p.%s.poll_out_after_connect", modes[m].tag); line(nm, "rc=%d revents=0x%x", r, p.revents);
        so = -1; l = sizeof(so);
        r = getsockopt(fd, SOL_SOCKET, SO_ERROR, &so, &l); snprintf(nm, sizeof(nm), "p.%s.so_error_after_connect", modes[m].tag); line(nm, "rc=%d val=%d", r, so);
        r = send(fd, "x", 1, MSG_NOSIGNAL); e = r < 0 ? errno : 0; snprintf(nm, sizeof(nm), "p.%s.send", modes[m].tag); line(nm, "rc=%d errno=%d", r, e);
        r = send(fd, "x", 1, MSG_NOSIGNAL); e = r < 0 ? errno : 0; snprintf(nm, sizeof(nm), "p.%s.send2", modes[m].tag); line(nm, "rc=%d errno=%d", r, e);
        if (ep >= 0) close(ep);
        close(fd);
    }
    close(lfd);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    {   /* the guest has nothing configured: bring lo up if we may (a no-op natively) */
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        struct ifreq ifr;

        memset(&ifr, 0, sizeof(ifr)); strcpy(ifr.ifr_name, "lo");
        if (fd >= 0 && ioctl(fd, SIOCGIFFLAGS, &ifr) == 0 && !(ifr.ifr_flags & IFF_UP)) {
            ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
            ioctl(fd, SIOCSIFFLAGS, &ifr);
        }
        if (fd >= 0) close(fd);
    }
    if (getuid() == 0) {                                /* the guest runs this as root; Steam does not: capability-dependent options (SO_MARK, SO_BINDTODEVICE, *FORCE) must answer as for uid 1000 */
        if (setgroups(0, NULL) != 0 || setgid(1000) != 0 || setuid(1000) != 0) {
            printf("M|drop_privileges|failed errno=%d\n", errno);
            return 1;
        }
    }
    line("uid", "val=%d", (int)getuid() == 0);
    creation();
    opt_matrix();
    special_opts();
    ioctls();
    connects();
    udp();
    epolls();
    prepoll();
    printf("M|done|\n");
    return 0;
}
