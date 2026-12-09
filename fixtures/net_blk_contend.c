/* Bounded network/disk contention probe. Both arms write the same number of
 * O_DIRECT bytes; use different output paths so no previous file is reused. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define BLOCK 4096
#define ITERATIONS 512
#define STREAMS 4

struct stream { int client, peer; pthread_t tx, rx; unsigned long bytes; };
static int running = 1;
static char buffer[BLOCK] __attribute__((aligned(BLOCK)));

static double seconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void *send_loop(void *arg)
{
    struct stream *s = arg;
    while (__atomic_load_n(&running, __ATOMIC_ACQUIRE)) {
        ssize_t n = send(s->client, buffer, sizeof(buffer), MSG_NOSIGNAL);
        if (n <= 0) break;
        __atomic_add_fetch(&s->bytes, (unsigned long)n, __ATOMIC_RELAXED);
    }
    shutdown(s->client, SHUT_WR);
    return NULL;
}

static void *recv_loop(void *arg)
{
    struct stream *s = arg;
    char data[BLOCK];
    while (recv(s->peer, data, sizeof(data), 0) > 0) {}
    return NULL;
}

int main(int argc, char **argv)
{
    struct stream streams[STREAMS] = {{0}};
    void *aligned = NULL;
    unsigned long total = 0;
    double begin, end;
    int fd, load;

    if (argc != 3 || (strcmp(argv[1], "idle") && strcmp(argv[1], "load"))) {
        fprintf(stderr, "usage: %s idle|load output-file\n", argv[0]);
        return 2;
    }
    load = !strcmp(argv[1], "load");
    if (posix_memalign(&aligned, BLOCK, BLOCK)) return 3;
    memset(aligned, 0x53, BLOCK);
    fd = open(argv[2], O_CREAT | O_TRUNC | O_WRONLY | O_DIRECT, 0600);
    if (fd < 0) { perror("open O_DIRECT"); free(aligned); return 4; }
    if (load) for (int i = 0; i < STREAMS; ++i) {
        struct sockaddr_in addr = {.sin_family = AF_INET,
            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        socklen_t addrlen = sizeof(addr);
        int listener = socket(AF_INET, SOCK_STREAM, 0);

        if (listener < 0 || bind(listener, (void *)&addr, sizeof(addr)) ||
            listen(listener, 1) || getsockname(listener, (void *)&addr, &addrlen))
            { perror("TCP listener"); return 5; }
        streams[i].client = socket(AF_INET, SOCK_STREAM, 0);
        if (streams[i].client < 0 ||
            connect(streams[i].client, (void *)&addr, addrlen))
            { perror("TCP connect"); return 5; }
        streams[i].peer = accept(listener, NULL, NULL);
        close(listener);
        if (streams[i].peer < 0 ||
            pthread_create(&streams[i].rx, NULL, recv_loop, &streams[i]) ||
            pthread_create(&streams[i].tx, NULL, send_loop, &streams[i])) return 6;
    }
    begin = seconds();
    for (int i = 0; i < ITERATIONS; ++i) {
        ssize_t n = write(fd, aligned, BLOCK);
        if (n != BLOCK) { perror("write"); return 7; }
    }
    if (fsync(fd)) { perror("fsync"); return 8; }
    end = seconds();
    __atomic_store_n(&running, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < (load ? STREAMS : 0); ++i) {
        shutdown(streams[i].client, SHUT_RDWR);
        shutdown(streams[i].peer, SHUT_RDWR);
        pthread_join(streams[i].tx, NULL);
        pthread_join(streams[i].rx, NULL);
        close(streams[i].client); close(streams[i].peer);
        total += streams[i].bytes;
    }
    printf("NET_BLK_RESULT load=%d disk_mbps=%.3f net_bytes=%lu elapsed=%.6f\n",
           load, ITERATIONS * BLOCK / (end - begin) / 1e6, total, end - begin);
    close(fd);
    unlink(argv[2]);
    free(aligned);
    return 0;
}
