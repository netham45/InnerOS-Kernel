/* Idle poll probe: identical socket set in the baseline and cache build. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PAIRS 32
#define ROUNDS 200
int main(void)
{
    int fds[PAIRS][2];
    struct pollfd watches[PAIRS];
    struct timespec begin, end;

    for (int i = 0; i < PAIRS; ++i) {
        struct sockaddr_in addr = {.sin_family=AF_INET,
            .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
        socklen_t len = sizeof(addr);
        int listener = socket(AF_INET, SOCK_STREAM, 0);

        if (listener < 0 || bind(listener, (void *)&addr, len) ||
            listen(listener, 1) || getsockname(listener, (void *)&addr, &len))
            { perror("listen"); return 1; }
        fds[i][0] = socket(AF_INET, SOCK_STREAM, 0);
        if (fds[i][0] < 0 || connect(fds[i][0], (void *)&addr, len))
            { perror("connect"); return 1; }
        fds[i][1] = accept(listener, NULL, NULL);
        close(listener);
        if (fds[i][1] < 0) { perror("accept"); return 1; }
        watches[i] = (struct pollfd){.fd=fds[i][0],.events=POLLIN};
    }
    clock_gettime(CLOCK_MONOTONIC, &begin);
    for (int i = 0; i < ROUNDS; ++i) {
        int n = poll(watches, PAIRS, 0);
        if (n != 0) {
            fprintf(stderr,"unexpected idle readiness: %d at %d\n",n,i);
            return 2;
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &end);
    printf("NET_POLL_IDLE_RESULT sockets=%d rounds=%d elapsed_ns=%lld\n",
           PAIRS, ROUNDS,
           (long long)(end.tv_sec-begin.tv_sec)*1000000000LL + end.tv_nsec-begin.tv_nsec);
    for (int i = 0; i < PAIRS; ++i) { close(fds[i][0]); close(fds[i][1]); }
    return 0;
}
