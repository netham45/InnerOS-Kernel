/* udp_cmsg.c: the control messages a QUIC stack reads on a UDP receive (IP_RECVTOS, IP_RECVTTL, IP_PKTINFO, IP_RECVORIGDSTADDR and the IPv6 counterparts
 * IPV6_RECVTCLASS, IPV6_RECVHOPLIMIT, IPV6_RECVPKTINFO, IPV6_RECVORIGDSTADDR) over loopback, printed in a normalised form: run on LKL and on native Linux and diff.
 * gcc -O1 -static.  usage: udp_cmsg */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#ifndef IPV6_RECVORIGDSTADDR
#define IPV6_RECVORIGDSTADDR 74
#endif
#ifndef IPV6_ORIGDSTADDR
#define IPV6_ORIGDSTADDR 74
#endif

struct line { int level, type; char text[160]; };
static int cmp(const void *a, const void *b)
{
    const struct line *x = a, *y = b;
    return x->level != y->level ? x->level - y->level : x->type - y->type;
}

static void one(const char *name, int fam, int tos_on)
{
    int r = socket(fam, SOCK_DGRAM, 0), s = socket(fam, SOCK_DGRAM, 0), one = 1, v;
    struct sockaddr_storage a; socklen_t al;
    struct line lines[16]; int n = 0;
    char buf[64], cbuf[512];
    struct iovec iov = { buf, sizeof buf };
    struct sockaddr_storage from;
    struct msghdr m = { .msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof cbuf };
    int ifidx = (int)if_nametoindex("lo");

    memset(&a, 0, sizeof a);
    if (fam == AF_INET) {
        struct sockaddr_in *p = (void *)&a; p->sin_family = AF_INET; p->sin_addr.s_addr = htonl(INADDR_LOOPBACK); al = sizeof *p;
    } else {
        struct sockaddr_in6 *p = (void *)&a; p->sin6_family = AF_INET6; p->sin6_addr = in6addr_loopback; al = sizeof *p;
    }
    if (r < 0 || s < 0) { printf("%s socket failed errno %d\n", name, errno); return; }
    if (bind(r, (void *)&a, al) != 0) { printf("%s bind failed errno %d\n", name, errno); return; }
    getsockname(r, (void *)&a, &al);
    if (fam == AF_INET) {
        printf("%s setopt RECVTOS %d RECVTTL %d PKTINFO %d ORIGDST %d\n", name,
               setsockopt(r, IPPROTO_IP, IP_RECVTOS, &one, sizeof one), setsockopt(r, IPPROTO_IP, IP_RECVTTL, &one, sizeof one),
               setsockopt(r, IPPROTO_IP, IP_PKTINFO, &one, sizeof one), setsockopt(r, IPPROTO_IP, IP_RECVORIGDSTADDR, &one, sizeof one));
        v = tos_on; (void)setsockopt(s, IPPROTO_IP, IP_TOS, &v, sizeof v);
    } else {
        printf("%s setopt RECVTCLASS %d RECVHOPLIMIT %d RECVPKTINFO %d ORIGDST %d\n", name,
               setsockopt(r, IPPROTO_IPV6, IPV6_RECVTCLASS, &one, sizeof one), setsockopt(r, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, &one, sizeof one),
               setsockopt(r, IPPROTO_IPV6, IPV6_RECVPKTINFO, &one, sizeof one), setsockopt(r, IPPROTO_IPV6, IPV6_RECVORIGDSTADDR, &one, sizeof one));
        v = tos_on; (void)setsockopt(s, IPPROTO_IPV6, IPV6_TCLASS, &v, sizeof v);
    }
    if (sendto(s, "x", 1, 0, (void *)&a, al) != 1) { printf("%s sendto failed errno %d\n", name, errno); return; }
    {
        int got = -1;
        for (int i = 0; i < 100 && got < 0; i++) { got = (int)recvmsg(r, &m, MSG_DONTWAIT); if (got < 0) usleep(20000); }
        printf("%s recv %d flags_ctrunc %d\n", name, got, !!(m.msg_flags & MSG_CTRUNC));
    }
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c && n < 16; c = CMSG_NXTHDR(&m, c)) {
        struct line *l = &lines[n++];
        unsigned char *d = CMSG_DATA(c); size_t len = c->cmsg_len - CMSG_LEN(0);

        l->level = c->cmsg_level; l->type = c->cmsg_type; l->text[0] = 0;
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TOS) snprintf(l->text, sizeof l->text, "IP_TOS len %zu val 0x%02x", len, d[0]);
        else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TTL) { int t; memcpy(&t, d, sizeof t); snprintf(l->text, sizeof l->text, "IP_TTL len %zu val %d", len, t); }
        else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
            struct in_pktinfo pi; char as[32]; memcpy(&pi, d, sizeof pi); inet_ntop(AF_INET, &pi.ipi_addr, as, sizeof as);
            snprintf(l->text, sizeof l->text, "IP_PKTINFO len %zu addr %s ifindex_is_lo %d", len, as, pi.ipi_ifindex == ifidx);
        } else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_ORIGDSTADDR) {
            struct sockaddr_in sa; char as[32]; memcpy(&sa, d, sizeof sa); inet_ntop(AF_INET, &sa.sin_addr, as, sizeof as);
            snprintf(l->text, sizeof l->text, "IP_ORIGDSTADDR len %zu family %d addr %s port_is_bound %d", len, sa.sin_family, as, sa.sin_port == ((struct sockaddr_in *)&a)->sin_port);
        } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_TCLASS) { int t; memcpy(&t, d, sizeof t); snprintf(l->text, sizeof l->text, "IPV6_TCLASS len %zu val 0x%02x", len, t); }
        else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_HOPLIMIT) { int t; memcpy(&t, d, sizeof t); snprintf(l->text, sizeof l->text, "IPV6_HOPLIMIT len %zu val %d", len, t); }
        else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) {
            struct in6_pktinfo pi; char as[64]; memcpy(&pi, d, sizeof pi); inet_ntop(AF_INET6, &pi.ipi6_addr, as, sizeof as);
            snprintf(l->text, sizeof l->text, "IPV6_PKTINFO len %zu addr %s ifindex_is_lo %d", len, as, (int)pi.ipi6_ifindex == ifidx);
        } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_ORIGDSTADDR) {
            struct sockaddr_in6 sa; char as[64]; memcpy(&sa, d, sizeof sa); inet_ntop(AF_INET6, &sa.sin6_addr, as, sizeof as);
            snprintf(l->text, sizeof l->text, "IPV6_ORIGDSTADDR len %zu family %d addr %s port_is_bound %d", len, sa.sin6_family, as, sa.sin6_port == ((struct sockaddr_in6 *)&a)->sin6_port);
        } else snprintf(l->text, sizeof l->text, "level %d type %d len %zu", c->cmsg_level, c->cmsg_type, len);
    }
    qsort(lines, n, sizeof lines[0], cmp);
    for (int i = 0; i < n; i++) printf("%s cmsg %s\n", name, lines[i].text);
    close(r); close(s);
}

int main(void)
{
    one("udp4 tos=0x10", AF_INET, 0x10);
    one("udp4 tos=0x00", AF_INET, 0x00);
    one("udp6 tclass=0x20", AF_INET6, 0x20);
    one("udp6 tclass=0x00", AF_INET6, 0x00);
    return 0;
}
