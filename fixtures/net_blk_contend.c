/* Bounded network/disk contention probe. Both arms write the same number of
 * O_DIRECT bytes; use different output paths so no previous file is reused.
 * Optional test-only TCP MB/s and disk MiB arguments permit equal-load A/B
 * comparisons. tx_cpu_s/rx_cpu_s are guest sender/receiver thread clocks;
 * host worker/pump CPU must be measured separately on the VM host. */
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

struct stream { int client, peer; pthread_t tx, rx; unsigned long bytes; double rate_bps, tx_cpu_s, rx_cpu_s; };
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
    struct timespec start, end;
    double due = seconds();
    unsigned long pace_bytes = 0;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &start);
    while (__atomic_load_n(&running, __ATOMIC_ACQUIRE)) {
        ssize_t n = send(s->client, buffer, sizeof(buffer), MSG_NOSIGNAL);
        if (n <= 0) break;
        __atomic_add_fetch(&s->bytes, (unsigned long)n, __ATOMIC_RELAXED);
        if (s->rate_bps > 0 && (pace_bytes += (unsigned long)n) >= 16 * BLOCK) {
            double now;
            due += pace_bytes / s->rate_bps;
            pace_bytes = 0;
            now = seconds();
            if (due > now) {
                double delay = due - now;
                struct timespec pause = { (time_t)delay,
                    (long)((delay - (time_t)delay) * 1e9) };
                nanosleep(&pause, NULL);
            } else {
                due = now;
            }
        }
    }
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &end);
    s->tx_cpu_s = end.tv_sec - start.tv_sec
                + (end.tv_nsec - start.tv_nsec) * 1e-9;
    shutdown(s->client, SHUT_WR);
    return NULL;
}

static void *recv_loop(void *arg)
{
    struct stream *s = arg;
    struct timespec start, end;
    char data[BLOCK];
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &start);
    while (recv(s->peer, data, sizeof(data), 0) > 0) {}
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &end);
    s->rx_cpu_s = end.tv_sec - start.tv_sec
                + (end.tv_nsec - start.tv_nsec) * 1e-9;
    return NULL;
}

int main(int argc, char **argv)
{
    struct stream streams[STREAMS] = {{0}};
    void *aligned = NULL;
    unsigned long total = 0;
    double begin, end;
    int fd, load, iterations = ITERATIONS;
    double rate_mbps = 0, tx_cpu_s = 0, rx_cpu_s = 0;

    if (argc < 3 || argc > 5 ||
        (strcmp(argv[1], "idle") && strcmp(argv[1], "load"))) {
        fprintf(stderr, "usage: %s idle|load output-file [network-MBps [disk-MiB]]\n", argv[0]);
        return 2;
    }
    if (argc >= 4) {
        char *end;
        rate_mbps = strtod(argv[3], &end);
        if (*end || !(rate_mbps > 0)) return 2;
    }
    if (argc == 5) {
        char *end;
        long mib = strtol(argv[4], &end, 10);
        if (*end || mib < 1 || mib > 32) return 2;
        iterations = (int)(mib * 1024 * 1024 / BLOCK);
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
        streams[i].rate_bps = rate_mbps * 1e6 / STREAMS;
        if (streams[i].peer < 0 ||
            pthread_create(&streams[i].rx, NULL, recv_loop, &streams[i]) ||
            pthread_create(&streams[i].tx, NULL, send_loop, &streams[i])) return 6;
    }
    begin = seconds();
    for (int i = 0; i < iterations; ++i) {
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
        tx_cpu_s += streams[i].tx_cpu_s;
        rx_cpu_s += streams[i].rx_cpu_s;
    }
    printf("NET_BLK_RESULT load=%d disk_mbps=%.3f net_bytes=%lu elapsed=%.6f net_cap_mbps=%.1f tx_cpu_s=%.6f rx_cpu_s=%.6f disk_bytes=%d\n",
           load, iterations * BLOCK / (end - begin) / 1e6, total, end - begin,
           rate_mbps, tx_cpu_s, rx_cpu_s, iterations * BLOCK);
    close(fd);
    unlink(argv[2]);
    free(aligned);
    return 0;
}
