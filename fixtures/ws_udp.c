/* ws_udp.c: Winsock2 UDP socket options applied by QUIC stacks (quinn-udp / neqo): per option the setsockopt result and WSAGetLastError, IPv4 and IPv6.
 * Build: x86_64-w64-mingw32-gcc -O1 -o ws_udp.exe ws_udp.c -lws2_32.   Run under Wine on LKL and natively and diff. */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#ifndef IP_DONTFRAGMENT
#define IP_DONTFRAGMENT 14
#endif
#ifndef IP_PKTINFO
#define IP_PKTINFO 19
#endif
#ifndef IP_RECVTTL
#define IP_RECVTTL 21
#endif
#ifndef IP_RECVTOS
#define IP_RECVTOS 40
#endif
#ifndef IP_RECVECN
#define IP_RECVECN 50
#endif
#ifndef IPV6_DONTFRAG
#define IPV6_DONTFRAG 14
#endif
#ifndef IPV6_RECVTCLASS
#define IPV6_RECVTCLASS 40
#endif
#ifndef IPV6_RECVECN
#define IPV6_RECVECN 50
#endif
#ifndef IPV6_PKTINFO
#define IPV6_PKTINFO 19
#endif
#ifndef IPV6_V6ONLY
#define IPV6_V6ONLY 27
#endif
#ifndef IPV6_HOPLIMIT
#define IPV6_HOPLIMIT 21
#endif
struct o { const char *n; int lvl, opt; };
static const struct o V4[] = { { "IP_DONTFRAGMENT", IPPROTO_IP, IP_DONTFRAGMENT }, { "IP_PKTINFO", IPPROTO_IP, IP_PKTINFO }, { "IP_RECVTTL", IPPROTO_IP, IP_RECVTTL }, { "IP_RECVTOS", IPPROTO_IP, IP_RECVTOS },
	{ "IP_RECVECN", IPPROTO_IP, IP_RECVECN }, { "IP_TOS", IPPROTO_IP, IP_TOS }, { "IP_TTL", IPPROTO_IP, IP_TTL }, { "SO_RCVBUF", SOL_SOCKET, SO_RCVBUF }, { "SO_REUSEADDR", SOL_SOCKET, SO_REUSEADDR },
	{ "UDP_SEND_MSG_SIZE", IPPROTO_UDP, 2 }, { "UDP_RECV_MAX_COALESCED_SIZE", IPPROTO_UDP, 3 } };
static const struct o V6[] = { { "IPV6_V6ONLY", IPPROTO_IPV6, IPV6_V6ONLY }, { "IPV6_DONTFRAG", IPPROTO_IPV6, IPV6_DONTFRAG }, { "IPV6_PKTINFO", IPPROTO_IPV6, IPV6_PKTINFO }, { "IPV6_RECVTCLASS", IPPROTO_IPV6, IPV6_RECVTCLASS },
	{ "IPV6_RECVECN", IPPROTO_IPV6, IPV6_RECVECN }, { "IPV6_HOPLIMIT", IPPROTO_IPV6, IPV6_HOPLIMIT }, { "SO_RCVBUF", SOL_SOCKET, SO_RCVBUF } };
static void run(const char *fam, int af, const struct o *t, int n)
{
	for (int i = 0; i < n; i++) {
		SOCKET s = socket(af, SOCK_DGRAM, IPPROTO_UDP); DWORD v = t[i].opt == SO_RCVBUF ? 1 << 20 : 1; int r;
		if (s == INVALID_SOCKET) { printf("%s socket failed %d\n", fam, WSAGetLastError()); return; }
		r = setsockopt(s, t[i].lvl, t[i].opt, (const char *)&v, sizeof v);
		printf("%-5s %-28s -> %d err %d\n", fam, t[i].n, r, r ? WSAGetLastError() : 0);
		closesocket(s);
	}
}
int main(void)
{
	WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
	run("udp4", AF_INET, V4, sizeof V4 / sizeof V4[0]); run("udp6", AF_INET6, V6, sizeof V6 / sizeof V6[0]);
	{ SOCKET s = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP); DWORD z = 0; struct sockaddr_in6 a = { 0 }; int r1, r2; a.sin6_family = AF_INET6; a.sin6_addr = in6addr_any;
	  r1 = setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (char *)&z, sizeof z); r2 = bind(s, (struct sockaddr *)&a, sizeof a);
	  printf("udp6 V6ONLY=0 -> %d err %d; bind [::]:0 -> %d err %d\n", r1, r1 ? WSAGetLastError() : 0, r2, r2 ? WSAGetLastError() : 0); closesocket(s); }
	return 0;
}
