/* recv01 livelock bisect. usage: recv_badbuf <variant>
 * a tcp recv(-1buf)   b tcp read(-1buf)   c unix recv(-1buf)   d tcp MSG_OOB   e tcp MSG_ERRQUEUE
 * f pipe read(-1buf)  g /dev/zero read(-1buf)  h tcp recv(top-of-4G-1 buf)  i tcp recv(buf near 0x7fffffff)
 * j unix recv(0 buf)  k tcp connect(INADDR_ANY)+select only (no recv) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
static char buf[1024];
static int tcp_pair(int any)
{
	struct sockaddr_in a = {.sin_family = AF_INET}; socklen_t l = sizeof a;
	int s = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0), n;
	bind(s, (void *)&a, l); listen(s, 10); getsockname(s, (void *)&a, &l);
	if (!any) a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(c, (void *)&a, l) < 0) { perror("connect"); exit(2); }
	n = accept(s, 0, 0); write(n, "hoser\n", 6);
	fd_set r; struct timeval t = {2, 0}; FD_ZERO(&r); FD_SET(c, &r);
	if (select(c + 1, &r, 0, 0, &t) != 1) { puts("select: nothing ready"); exit(2); }
	return c;
}
int main(int argc, char **argv)
{
	char v = argv[1][0]; long r; int fd, sv[2];
	setvbuf(stdout, 0, _IONBF, 0);
	printf("variant %c ptr=%zu\n", v, sizeof(void *));
	switch (v) {
	case 'a': fd = tcp_pair(1); r = recv(fd, (void *)-1, sizeof buf, 0); break;
	case 'b': fd = tcp_pair(1); r = read(fd, (void *)-1, sizeof buf); break;
	case 'c': socketpair(AF_UNIX, SOCK_STREAM, 0, sv); write(sv[1], "x", 1); r = recv(sv[0], (void *)-1, sizeof buf, 0); break;
	case 'd': fd = tcp_pair(1); r = recv(fd, buf, sizeof buf, MSG_OOB); break;
	case 'e': fd = tcp_pair(1); r = recv(fd, buf, sizeof buf, MSG_ERRQUEUE); break;
	case 'f': pipe(sv); write(sv[1], "x", 1); r = read(sv[0], (void *)-1, sizeof buf); break;
	case 'g': fd = open("/dev/zero", O_RDONLY); r = read(fd, (void *)-1, sizeof buf); break;
	case 'h': fd = tcp_pair(1); r = recv(fd, (void *)0xfffffc00u, sizeof buf, 0); break;
	case 'i': fd = tcp_pair(1); r = recv(fd, (void *)0x7ffffc00u, sizeof buf, 0); break;
	case 'j': socketpair(AF_UNIX, SOCK_STREAM, 0, sv); write(sv[1], "x", 1); r = recv(sv[0], 0, sizeof buf, 0); break;
	case 'k': fd = tcp_pair(1); r = 0; break;
	default: return 3;
	}
	printf("ret=%ld errno=%d (%s)\n", r, errno, strerror(errno));
	return 0;
}
