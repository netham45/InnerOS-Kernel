#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* IP_PKTINFO check: a wildcard UDP socket, IP_PKTINFO and IP_RECVTTL enabled, a datagram sent to DEST (default 127.0.0.1) port 6000
 * from a second socket (DEST "wait": send nothing and wait up to 20 s for a datagram that arrives through a BOOT --forward); prints the destination address the guest was told (in_pktinfo.ipi_addr / ipi_spec_dst) and the TTL.
 * usage: pktinfo_probe [DEST_IPV4]    one JSON line, exit 0 when a pktinfo message arrived. */
int main(int argc, char **argv)
{
    const char *dest = argc > 1 ? argv[1] : "127.0.0.1";
    int rx = socket(AF_INET, SOCK_DGRAM, 0), tx = socket(AF_INET, SOCK_DGRAM, 0), on = 1;
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(6000) }, to = { .sin_family = AF_INET, .sin_port = htons(6000) };
    char data[16], ctl[256], a1[32] = "-", a2[32] = "-";
    struct iovec iov = { data, sizeof(data) };
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof(ctl) };
    int got = 0, ttl = -1, n, i;

    if (rx < 0 || tx < 0 || (strcmp(dest, "wait") != 0 && inet_pton(AF_INET, dest, &to.sin_addr) != 1)) { printf("{\"fixture\":\"pktinfo_probe\",\"error\":\"setup\"}\n"); return 2; }
    if (bind(rx, (struct sockaddr *)&any, sizeof(any)) < 0 || setsockopt(rx, IPPROTO_IP, IP_PKTINFO, &on, sizeof(on)) < 0 ||
        setsockopt(rx, IPPROTO_IP, IP_RECVTTL, &on, sizeof(on)) < 0) {
        printf("{\"fixture\":\"pktinfo_probe\",\"error\":\"bind/sockopt\",\"errno\":%d}\n", errno);
        return 2;
    }
    if (strcmp(dest, "wait") != 0 && sendto(tx, "ping", 4, 0, (struct sockaddr *)&to, sizeof(to)) != 4) { printf("{\"fixture\":\"pktinfo_probe\",\"error\":\"sendto\",\"errno\":%d}\n", errno); return 2; }
    for (i = 0; i < 1000; i++) {
        mh.msg_controllen = sizeof(ctl);
        n = (int)recvmsg(rx, &mh, MSG_DONTWAIT);
        if (n >= 0) break;
        usleep(20000);
    }
    if (n < 0) { printf("{\"fixture\":\"pktinfo_probe\",\"error\":\"recvmsg\",\"errno\":%d}\n", errno); return 2; }
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
            struct in_pktinfo *pi = (struct in_pktinfo *)CMSG_DATA(c);

            inet_ntop(AF_INET, &pi->ipi_addr, a1, sizeof(a1));
            inet_ntop(AF_INET, &pi->ipi_spec_dst, a2, sizeof(a2));
            got = 1;
        } else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TTL) {
            memcpy(&ttl, CMSG_DATA(c), sizeof(ttl));
        }
    }
    printf("{\"fixture\":\"pktinfo_probe\",\"dest\":\"%s\",\"pktinfo\":%s,\"ipi_addr\":\"%s\",\"ipi_spec_dst\":\"%s\",\"ttl\":%d,\"bytes\":%d}\n",
        dest, got ? "true" : "false", a1, a2, ttl, n);
    return got ? 0 : 1;
}
