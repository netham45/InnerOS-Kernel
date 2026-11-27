/* udp_sockopts.c: setsockopt/getsockopt results of the options a QUIC stack (quinn-udp/neqo through Wine's winsock) applies to UDP sockets, on AF_INET and AF_INET6 (plus a TCP and a raw sanity row).
 * Prints "family level opt value -> rc errno" lines; run on LKL and on native Linux and diff.  gcc -O1 -static.  usage: udp_sockopts [-v] */
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <netinet/udp.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <arpa/inet.h>
#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif
#ifndef UDP_GRO
#define UDP_GRO 104
#endif
#ifndef IP_RECVERR
#define IP_RECVERR 11
#endif
#ifndef IPV6_DONTFRAG
#define IPV6_DONTFRAG 62
#endif
#ifndef IP_RECVFRAGSIZE
#define IP_RECVFRAGSIZE 25
#endif
#ifndef IPV6_RECVFRAGSIZE
#define IPV6_RECVFRAGSIZE 77
#endif
struct o { const char *name; int level, opt; int val; };
static const struct o V4[] = {
	{ "IP_MTU_DISCOVER=DONT", IPPROTO_IP, IP_MTU_DISCOVER, IP_PMTUDISC_DONT }, { "IP_MTU_DISCOVER=DO", IPPROTO_IP, IP_MTU_DISCOVER, IP_PMTUDISC_DO },
	{ "IP_MTU_DISCOVER=PROBE", IPPROTO_IP, IP_MTU_DISCOVER, IP_PMTUDISC_PROBE }, { "IP_PKTINFO", IPPROTO_IP, IP_PKTINFO, 1 }, { "IP_RECVTOS", IPPROTO_IP, IP_RECVTOS, 1 },
	{ "IP_RECVTTL", IPPROTO_IP, IP_RECVTTL, 1 }, { "IP_TOS", IPPROTO_IP, IP_TOS, 0x10 }, { "IP_TTL", IPPROTO_IP, IP_TTL, 64 }, { "IP_RECVERR", IPPROTO_IP, IP_RECVERR, 1 },
	{ "IP_RECVORIGDSTADDR", IPPROTO_IP, IP_RECVORIGDSTADDR, 1 }, { "IP_RECVFRAGSIZE", IPPROTO_IP, IP_RECVFRAGSIZE, 1 }, { "IP_FREEBIND", IPPROTO_IP, IP_FREEBIND, 1 },
	{ "IP_MULTICAST_LOOP", IPPROTO_IP, IP_MULTICAST_LOOP, 1 }, { "IP_MULTICAST_TTL", IPPROTO_IP, IP_MULTICAST_TTL, 1 },
	{ "UDP_SEGMENT", IPPROTO_UDP, UDP_SEGMENT, 1200 }, { "UDP_GRO", IPPROTO_UDP, UDP_GRO, 1 }, { "UDP_CORK", IPPROTO_UDP, 1, 1 },
	{ "SO_RCVBUF", SOL_SOCKET, SO_RCVBUF, 1 << 20 }, { "SO_SNDBUF", SOL_SOCKET, SO_SNDBUF, 1 << 20 }, { "SO_REUSEADDR", SOL_SOCKET, SO_REUSEADDR, 1 },
	{ "SO_REUSEPORT", SOL_SOCKET, SO_REUSEPORT, 1 }, { "SO_BROADCAST", SOL_SOCKET, SO_BROADCAST, 1 }, { "SO_TIMESTAMP", SOL_SOCKET, SO_TIMESTAMP, 1 },
	{ "SO_TIMESTAMPNS", SOL_SOCKET, SO_TIMESTAMPNS, 1 }, { "SO_RXQ_OVFL", SOL_SOCKET, SO_RXQ_OVFL, 1 }, { "SO_BUSY_POLL", SOL_SOCKET, SO_BUSY_POLL, 0 },
	{ "SO_NO_CHECK", SOL_SOCKET, SO_NO_CHECK, 1 }, { "SO_PRIORITY", SOL_SOCKET, SO_PRIORITY, 1 }, { "SO_MARK", SOL_SOCKET, SO_MARK, 1 }, { "SO_PASSCRED", SOL_SOCKET, SO_PASSCRED, 1 },
	{ "SO_KEEPALIVE", SOL_SOCKET, SO_KEEPALIVE, 1 }, { "SO_OOBINLINE", SOL_SOCKET, SO_OOBINLINE, 1 }, { "SO_LINGER-as-int", SOL_SOCKET, SO_LINGER, 1 },
};
static const struct o V6[] = {
	{ "IPV6_V6ONLY=0", IPPROTO_IPV6, IPV6_V6ONLY, 0 }, { "IPV6_V6ONLY=1", IPPROTO_IPV6, IPV6_V6ONLY, 1 }, { "IPV6_MTU_DISCOVER=DONT", IPPROTO_IPV6, IPV6_MTU_DISCOVER, IP_PMTUDISC_DONT },
	{ "IPV6_MTU_DISCOVER=DO", IPPROTO_IPV6, IPV6_MTU_DISCOVER, IP_PMTUDISC_DO }, { "IPV6_DONTFRAG", IPPROTO_IPV6, IPV6_DONTFRAG, 1 }, { "IPV6_RECVPKTINFO", IPPROTO_IPV6, IPV6_RECVPKTINFO, 1 },
	{ "IPV6_RECVTCLASS", IPPROTO_IPV6, IPV6_RECVTCLASS, 1 }, { "IPV6_TCLASS", IPPROTO_IPV6, IPV6_TCLASS, 0x10 }, { "IPV6_RECVHOPLIMIT", IPPROTO_IPV6, IPV6_RECVHOPLIMIT, 1 },
	{ "IPV6_UNICAST_HOPS", IPPROTO_IPV6, IPV6_UNICAST_HOPS, 64 }, { "IPV6_RECVERR", IPPROTO_IPV6, IPV6_RECVERR, 1 }, { "IPV6_RECVORIGDSTADDR", IPPROTO_IPV6, IPV6_RECVORIGDSTADDR, 1 },
	{ "IPV6_RECVFRAGSIZE", IPPROTO_IPV6, IPV6_RECVFRAGSIZE, 1 }, { "IPV6_FREEBIND", IPPROTO_IPV6, 78, 1 }, { "IPV6_MULTICAST_LOOP", IPPROTO_IPV6, IPV6_MULTICAST_LOOP, 1 },
	{ "UDP_SEGMENT", IPPROTO_UDP, UDP_SEGMENT, 1200 }, { "UDP_GRO", IPPROTO_UDP, UDP_GRO, 1 }, { "SO_RCVBUF", SOL_SOCKET, SO_RCVBUF, 1 << 20 }, { "SO_REUSEADDR", SOL_SOCKET, SO_REUSEADDR, 1 },
};
static void run(const char *fam, int af, int type, const struct o *t, int n)
{
	for (int i = 0; i < n; i++) {
		int s = socket(af, type, 0); if (s < 0) { printf("%s socket(%d) -> errno %d (%s)\n", fam, type, errno, strerror(errno)); return; }
		int v = t[i].val, r = setsockopt(s, t[i].level, t[i].opt, &v, sizeof v), e = errno;
		int g = -1; socklen_t gl = sizeof g; int rg = getsockopt(s, t[i].level, t[i].opt, &g, &gl), eg = errno;
		printf("%-5s %-26s set %d (errno %d %s)  get %d (errno %d) val %d\n", fam, t[i].name, r, r ? e : 0, r ? strerror(e) : "-", rg, rg ? eg : 0, rg ? -1 : g);
		close(s);
	}
}
int main(void)
{
	run("udp4", AF_INET, SOCK_DGRAM, V4, sizeof V4 / sizeof V4[0]);
	run("udp6", AF_INET6, SOCK_DGRAM, V6, sizeof V6 / sizeof V6[0]);
	run("tcp4", AF_INET, SOCK_STREAM, V4, 6);
	/* bind variants a QUIC stack uses: IPv6 dual-stack wildcard then v4-mapped */
	{ int s = socket(AF_INET6, SOCK_DGRAM, 0); int zero = 0; struct sockaddr_in6 a; memset(&a, 0, sizeof a); a.sin6_family = AF_INET6; a.sin6_addr = in6addr_any;
	  int r1 = setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero), e1 = errno, r2 = bind(s, (struct sockaddr *)&a, sizeof a), e2 = errno;
	  printf("udp6 V6ONLY=0 then bind([::]:0): set %d (errno %d), bind %d (errno %d)\n", r1, r1 ? e1 : 0, r2, r2 ? e2 : 0);
	  struct sockaddr_in6 b; socklen_t bl = sizeof b; getsockname(s, (struct sockaddr *)&b, &bl); printf("  getsockname family %d port %s\n", b.sin6_family, b.sin6_port ? "set" : "0"); close(s); }
	{ int s = socket(AF_INET, SOCK_DGRAM, 0); struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; int r = bind(s, (struct sockaddr *)&a, sizeof a), e = errno;
	  struct sockaddr_in c; memset(&c, 0, sizeof c); c.sin_family = AF_INET; c.sin_port = htons(9); inet_pton(AF_INET, "127.0.0.1", &c.sin_addr); int r2 = connect(s, (struct sockaddr *)&c, sizeof c), e2 = errno;
	  printf("udp4 bind %d (errno %d) connect(127.0.0.1:9) %d (errno %d)\n", r, r ? e : 0, r2, r2 ? e2 : 0); close(s); }

	/* wrong-family-level probes (Wine's wineserver does getsockopt(IPPROTO_IPV6, IPV6_V6ONLY) on AF_INET sockets and maps the errno: Linux answers EOPNOTSUPP for a level other than SOL_IP on an IPv4 socket) */
	{ static const struct { const char *n; int af, type, level, opt; } w[] = {
		{ "udp4 get IPPROTO_IPV6/IPV6_V6ONLY", AF_INET, SOCK_DGRAM, IPPROTO_IPV6, IPV6_V6ONLY }, { "udp4 get IPPROTO_IPV6/IPV6_UNICAST_HOPS", AF_INET, SOCK_DGRAM, IPPROTO_IPV6, IPV6_UNICAST_HOPS },
		{ "tcp4 get IPPROTO_IPV6/IPV6_V6ONLY", AF_INET, SOCK_STREAM, IPPROTO_IPV6, IPV6_V6ONLY }, { "udp6 get IPPROTO_IP/IP_TTL", AF_INET6, SOCK_DGRAM, IPPROTO_IP, IP_TTL },
		{ "udp4 get SOL_SOCKET/0x7fff(bad)", AF_INET, SOCK_DGRAM, SOL_SOCKET, 0x7fff }, { "udp4 get IPPROTO_IP/0x7fff(bad)", AF_INET, SOCK_DGRAM, IPPROTO_IP, 0x7fff },
		{ "udp4 get IPPROTO_UDP/0x7fff(bad)", AF_INET, SOCK_DGRAM, IPPROTO_UDP, 0x7fff }, { "udp4 get level 200", AF_INET, SOCK_DGRAM, 200, 1 } };
	  for (unsigned i = 0; i < sizeof w / sizeof w[0]; i++) {
		int s = socket(w[i].af, w[i].type, 0), v = 0, rg, eg, rs, es; socklen_t l = sizeof v;
		rg = getsockopt(s, w[i].level, w[i].opt, &v, &l); eg = errno; v = 1; rs = setsockopt(s, w[i].level, w[i].opt, &v, sizeof v); es = errno;
		printf("%-40s get %d (errno %d %s)  set %d (errno %d %s)\n", w[i].n, rg, rg ? eg : 0, rg ? strerror(eg) : "-", rs, rs ? es : 0, rs ? strerror(es) : "-"); close(s); } }
	return 0;
}
