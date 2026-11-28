/*
 * icmp_proxy_probe.c - Linux fixture for the ICMP echo proxy (LKL_TARGET_NET_ICMP, core/net/net_icmp.inc), run on the core in a FreeBSD slot VM by scripts/core-icmp.py.
 *
 * As root in the guest: bring lo and eth0 up statically (10.0.2.15/24, default route via the NAT NIC's router 10.0.2.2), then ping through a raw ICMP socket, the way iputils does after its
 * ping-socket attempt fails:
 *   dgram     socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP): reports the errno (the guest's host-socket layer answers EPROTONOSUPPORT, ping then falls back to a raw socket)
 *   gateway   10.0.2.2, answered by the NIC's router itself (the control: works with and without the proxy)
 *   target    argv[2] (a host beyond the gateway; the slot VM aliases an address on its lo0), COUNT echoes of 56 bytes
 *   full      one echo of 1472 bytes (1500-byte packet, a full 1514-byte reply frame)
 *   ttl1      one echo with IP_TTL 1 (the proxy does not forward it: no reply expected in either mode)
 *   subnet    10.0.2.99, a host of the guest's own subnet: the guest ARPs for it, the router answers ARP for the gateway only, so no echo frame is even sent (no reply in either mode)
 * Usage: icmp_proxy_probe {reply|timeout} TARGET.  `reply`: exit 0 only if the gateway and every target echo (also the full-size one) were answered and ttl1/subnet were not.
 * `timeout`: exit 0 only if the gateway was answered and the target, the full-size echo, ttl1 and subnet were not (what the guest saw before the proxy existed).
 * One JSON line per step on stdout (the core's console).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define COUNT 3

static int g_fail;

static void say(const char *step, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(const char *step, const char *fmt, ...)
{
    char buf[400];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("{\"fixture\":\"icmp_proxy_probe\",\"step\":\"%s\",%s}\n", step, buf);
    fflush(stdout);
}

static void sockaddr_in_of(struct sockaddr *sa, const char *ip)
{
    struct sockaddr_in *in = (struct sockaddr_in *)sa;

    memset(in, 0, sizeof(*in));
    in->sin_family = AF_INET;
    inet_pton(AF_INET, ip, &in->sin_addr);
}

static int ifup(int fd, const char *name, const char *addr, const char *mask)
{
    struct ifreq ifr;

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    if (addr != NULL) {
        sockaddr_in_of(&ifr.ifr_addr, addr);
        if (ioctl(fd, SIOCSIFADDR, &ifr) != 0)
            return -errno;
        sockaddr_in_of(&ifr.ifr_netmask, mask);
        if (ioctl(fd, SIOCSIFNETMASK, &ifr) != 0)
            return -errno;
    }
    if (ioctl(fd, SIOCGIFFLAGS, &ifr) != 0)
        return -errno;
    ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
    if (ioctl(fd, SIOCSIFFLAGS, &ifr) != 0)
        return -errno;
    return 0;
}

static unsigned short csum(const void *data, size_t n)
{
    const unsigned char *p = data;
    unsigned sum = 0;

    for (; n > 1; n -= 2, p += 2)
        sum += (unsigned)(p[0] << 8 | p[1]);
    if (n)
        sum += (unsigned)p[0] << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return htons((unsigned short)~sum);
}

static long long now_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000ll + ts.tv_nsec / 1000;
}

/* One echo request of `payload` bytes to `dst` and the wait (up to `wait_ms`) for its reply on the raw socket.  1 = answered (rtt in *rtt_us, reply ttl in *ttl), 0 = no reply, -errno on a send error. */
static int ping_once(int fd, const char *dst, unsigned id, unsigned seq, unsigned payload, int wait_ms, long long *rtt_us, int *ttl)
{
    unsigned char out[64 + 1500], in[2048];
    struct icmphdr *ic = (struct icmphdr *)out;
    struct sockaddr_in to;
    long long t0, deadline;
    unsigned i;

    memset(out, 0, sizeof(out));
    ic->type = ICMP_ECHO;
    ic->un.echo.id = htons((unsigned short)id);
    ic->un.echo.sequence = htons((unsigned short)seq);
    for (i = 0; i < payload; i++)
        out[sizeof(*ic) + i] = (unsigned char)(i * 7 + seq);
    ic->checksum = csum(out, sizeof(*ic) + payload);
    sockaddr_in_of((struct sockaddr *)&to, dst);
    t0 = now_us();
    if (sendto(fd, out, sizeof(*ic) + payload, 0, (struct sockaddr *)&to, sizeof(to)) < 0)
        return -errno;
    deadline = t0 + (long long)wait_ms * 1000;
    for (;;) {
        struct timeval tv;
        long long left = deadline - now_us();
        ssize_t n;
        const struct iphdr *ip;
        const struct icmphdr *r;
        unsigned ihl;

        if (left <= 0)
            return 0;
        tv.tv_sec = left / 1000000;
        tv.tv_usec = left % 1000000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        n = recv(fd, in, sizeof(in), 0);
        if (n < 0)
            return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -errno;
        ip = (const struct iphdr *)in;
        ihl = ip->ihl * 4u;
        if (n < (ssize_t)(ihl + sizeof(*r)) || ip->protocol != IPPROTO_ICMP)
            continue;
        r = (const struct icmphdr *)(in + ihl);
        if (r->type != ICMP_ECHOREPLY || ntohs(r->un.echo.id) != id || ntohs(r->un.echo.sequence) != seq)
            continue;
        if ((unsigned)n - ihl != sizeof(*r) + payload || memcmp(in + ihl + sizeof(*r), out + sizeof(*ic), payload) != 0)
            continue;                                   /* the payload must come back intact */
        *rtt_us = now_us() - t0;
        *ttl = ip->ttl;
        return 1;
    }
}

int main(int argc, char **argv)
{
    int want_reply, fd, e, i, answered = 0, ttl = 0, r;
    long long rtt = 0;
    unsigned id = (unsigned)getpid() & 0xffff;
    const char *target;
    struct rtentry rt;

    if (argc < 3 || (strcmp(argv[1], "reply") != 0 && strcmp(argv[1], "timeout") != 0)) {
        fprintf(stderr, "usage: icmp_proxy_probe {reply|timeout} TARGET\n");
        return 2;
    }
    want_reply = strcmp(argv[1], "reply") == 0;
    target = argv[2];

    fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (fd < 0) {
        say("raw-socket", "\"ok\":false,\"errno\":%d", errno);
        return 1;
    }
    e = ifup(fd, "lo", NULL, NULL);
    say("lo-up", "\"ok\":%s,\"errno\":%d", e == 0 ? "true" : "false", -e);
    for (i = 0; i < 100; i++) {                         /* eth0 is the virtio-net device probed during boot */
        struct ifreq ifr;

        memset(&ifr, 0, sizeof(ifr));
        strncpy(ifr.ifr_name, "eth0", IFNAMSIZ - 1);
        if (ioctl(fd, SIOCGIFINDEX, &ifr) == 0)
            break;
        usleep(100000);
    }
    e = ifup(fd, "eth0", "10.0.2.15", "255.255.255.0");
    say("eth0-up", "\"ok\":%s,\"errno\":%d", e == 0 ? "true" : "false", -e);
    if (e != 0)
        return 1;
    memset(&rt, 0, sizeof(rt));
    sockaddr_in_of(&rt.rt_dst, "0.0.0.0");
    sockaddr_in_of(&rt.rt_genmask, "0.0.0.0");
    sockaddr_in_of(&rt.rt_gateway, "10.0.2.2");
    rt.rt_flags = RTF_UP | RTF_GATEWAY;
    e = ioctl(fd, SIOCADDRT, &rt) == 0 ? 0 : -errno;
    say("default-route", "\"ok\":%s,\"errno\":%d", e == 0 ? "true" : "false", -e);
    if (e != 0)
        return 1;

    {                                                    /* iputils tries this first; a host-socket stack without it must answer EPROTONOSUPPORT / EACCES so that ping falls back */
        int d = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);

        say("dgram", "\"fd_ok\":%s,\"errno\":%d", d >= 0 ? "true" : "false", d >= 0 ? 0 : errno);
        if (d >= 0)
            close(d);
    }

    r = ping_once(fd, "10.0.2.2", id, 1, 56, 3000, &rtt, &ttl);       /* ARP for the gateway first (the NIC answers), then the echo */
    if (r != 1)
        r = ping_once(fd, "10.0.2.2", id, 2, 56, 3000, &rtt, &ttl);
    say("gateway", "\"answered\":%s,\"rtt_us\":%lld,\"ttl\":%d,\"rc\":%d", r == 1 ? "true" : "false", rtt, ttl, r);
    if (r != 1)
        g_fail = 1;

    for (i = 1; i <= COUNT; i++) {
        r = ping_once(fd, target, id, 100 + i, 56, 2500, &rtt, &ttl);
        say("target", "\"dst\":\"%s\",\"seq\":%d,\"answered\":%s,\"rtt_us\":%lld,\"ttl\":%d,\"rc\":%d", target, 100 + i, r == 1 ? "true" : "false", rtt, ttl, r);
        answered += r == 1;
        if (r < 0)
            g_fail = 1;
    }
    if (want_reply ? answered != COUNT : answered != 0)
        g_fail = 1;

    r = ping_once(fd, target, id, 200, 1472, 2500, &rtt, &ttl);
    say("full", "\"dst\":\"%s\",\"bytes\":1472,\"answered\":%s,\"rtt_us\":%lld,\"rc\":%d", target, r == 1 ? "true" : "false", rtt, r);
    if (r < 0 || (r == 1) != want_reply)
        g_fail = 1;

    {
        int one = 1;

        setsockopt(fd, IPPROTO_IP, IP_TTL, &one, sizeof(one));
        r = ping_once(fd, target, id, 300, 56, 1500, &rtt, &ttl);
        say("ttl1", "\"dst\":\"%s\",\"answered\":%s,\"rc\":%d", target, r == 1 ? "true" : "false", r);
        if (r != 0)
            g_fail = 1;
        one = 64;
        setsockopt(fd, IPPROTO_IP, IP_TTL, &one, sizeof(one));
    }
    r = ping_once(fd, "10.0.2.99", id, 400, 56, 1500, &rtt, &ttl);
    say("subnet", "\"dst\":\"10.0.2.99\",\"answered\":%s,\"rc\":%d", r == 1 ? "true" : "false", r);
    if (r != 0)
        g_fail = 1;

    say("result", "\"mode\":\"%s\",\"target_answered\":%d,\"ok\":%s", argv[1], answered, g_fail ? "false" : "true");
    return g_fail ? 1 : 0;
}
