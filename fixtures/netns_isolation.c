/* netns_isolation: a TCP/UDP socket in a private network namespace must live in that namespace's stack.
 * Run as root in a guest.  The child unshares CLONE_NEWNET, raises lo, listens on 127.0.0.1:PORT (TCP) and
 * binds UDP PORT; it then talks to itself.  The parent (init netns) must NOT reach either socket
 * (ECONNREFUSED / no datagram), and must be able to bind the same TCP port itself.
 * gcc -O2 -o netns_isolation netns_isolation.c && ./netns_isolation   -> prints "netns_isolation: ok", exit 0 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define PORT 41999
static int fail(const char *what) { fprintf(stderr, "netns_isolation: FAIL %s (errno %d %s)\n", what, errno, strerror(errno)); return 1; }

static struct sockaddr_in lo(void) { struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(PORT) }; inet_pton(AF_INET, "127.0.0.1", &a.sin_addr); return a; }

static int child(int ready_wr, int done_rd)
{
    if (unshare(CLONE_NEWNET)) return fail("unshare(CLONE_NEWNET)");
    int c = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq ifr; memset(&ifr, 0, sizeof ifr); strcpy(ifr.ifr_name, "lo");
    if (ioctl(c, SIOCGIFFLAGS, &ifr)) return fail("SIOCGIFFLAGS lo");
    ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
    if (ioctl(c, SIOCSIFFLAGS, &ifr)) return fail("SIOCSIFFLAGS lo up");
    close(c);
    struct sockaddr_in a = lo();
    int l = socket(AF_INET, SOCK_STREAM, 0), u = socket(AF_INET, SOCK_DGRAM, 0), one = 1;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(l, (void *)&a, sizeof a) || listen(l, 4)) return fail("child TCP bind/listen");
    if (bind(u, (void *)&a, sizeof a)) return fail("child UDP bind");
    int cl = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(cl, (void *)&a, sizeof a)) return fail("child TCP self connect");
    int s = accept(l, 0, 0); if (s < 0) return fail("child accept");
    if (write(cl, "tcp", 3) != 3) return fail("child TCP write");
    char b[8]; if (read(s, b, sizeof b) != 3) return fail("child TCP read");
    int uc = socket(AF_INET, SOCK_DGRAM, 0);
    if (sendto(uc, "udp", 3, 0, (void *)&a, sizeof a) != 3) return fail("child UDP send");
    if (recv(u, b, sizeof b, 0) != 3) return fail("child UDP recv");
    char go = 1; if (write(ready_wr, &go, 1) != 1) return 1;
    if (read(done_rd, &go, 1) < 0) return 1;                      /* keep the sockets open while the parent probes */
    return 0;
}

int main(void)
{
    int up[2], dn[2];
    if (pipe(up) || pipe(dn)) return fail("pipe");
    pid_t pid = fork();
    if (pid < 0) return fail("fork");
    if (pid == 0) _exit(child(up[1], dn[0]));
    char go; if (read(up[0], &go, 1) != 1) { int st; waitpid(pid, &st, 0); return fail("child did not become ready"); }
    struct sockaddr_in a = lo();
    int rc = 0, t = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(t, (void *)&a, sizeof a) == 0) rc = fail("parent reached the child's namespace listener");
    else if (errno != ECONNREFUSED) rc = fail("parent connect: wrong errno");
    close(t);
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (!rc && bind(l, (void *)&a, sizeof a)) rc = fail("parent could not bind the port the child namespace holds");
    close(l);
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    if (!rc && bind(u, (void *)&a, sizeof a)) rc = fail("parent could not bind the UDP port the child namespace holds");
    close(u);
    if (write(dn[1], "x", 1) != 1) rc = rc ? rc : fail("pipe write");
    int st; waitpid(pid, &st, 0);
    if (!rc && (!WIFEXITED(st) || WEXITSTATUS(st))) rc = fail("child failed");
    if (!rc) puts("netns_isolation: ok");
    return rc;
}
