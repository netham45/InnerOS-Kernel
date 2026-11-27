/* nbconnect_probe: a NON-BLOCKING TCP connect() to a loopback listener must return -1/EINPROGRESS on Linux (the SYN-ACK is processed after connect() releases the socket lock, so
 * the connection is never complete when connect() returns), and the completion is then reported by poll(POLLOUT).  Wine's wineserver forwards connect() to the host and,
 * when it returns 0, completes the Windows connect() synchronously WITHOUT posting FD_CONNECT; Chromium's TCPSocketWin::DoConnect treats a 0 return as NOTREACHED and then
 * waits for FD_CONNECT forever (Steam's CEF WebSocket "failed to reach open state").  Any 0 here is a parity bug.
 * usage: nbconnect_probe [iterations=20000] [threads=2]   prints the counts and NBCONNECT_RESULT PASS|FAIL.   build: gcc -O2 -pthread -o nbconnect_probe nbconnect_probe.c */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
static long iters;
static long immediate[16], inprogress[16], other[16], pollbad[16];
static void *worker(void *arg)
{
    long id = (long)arg;
    int l = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a = {0}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(l, (void *)&a, sizeof a); listen(l, 128); socklen_t n = sizeof a; getsockname(l, (void *)&a, &n);
    for (long i = 0; i < iters; i++) {
        int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        int r = connect(c, (void *)&a, sizeof a);
        if (r == 0) immediate[id]++;
        else if (errno == EINPROGRESS) {
            inprogress[id]++;
            struct pollfd p = { .fd = c, .events = POLLOUT };
            if (poll(&p, 1, 2000) != 1 || !(p.revents & POLLOUT)) pollbad[id]++;
        } else other[id]++;
        int s = accept(l, NULL, NULL); if (s >= 0) close(s);
        close(c);
    }
    close(l);
    return NULL;
}
int main(int argc, char **argv)
{
    iters = argc > 1 ? atol(argv[1]) : 20000; int th = argc > 2 ? atoi(argv[2]) : 2; pthread_t t[16]; if (th > 16) th = 16;
    for (long i = 0; i < th; i++) pthread_create(&t[i], NULL, worker, (void *)i);
    for (int i = 0; i < th; i++) pthread_join(t[i], NULL);
    long im = 0, ip = 0, ot = 0, pb = 0; for (int i = 0; i < th; i++) { im += immediate[i]; ip += inprogress[i]; ot += other[i]; pb += pollbad[i]; }
    printf("connects=%ld immediate_0=%ld EINPROGRESS=%ld other_errors=%ld poll_not_writable=%ld\n", im + ip + ot, im, ip, ot, pb);
    printf("NBCONNECT_RESULT %s\n", (im || ot || pb) ? "FAIL" : "PASS");
    return (im || ot || pb) != 0;
}
