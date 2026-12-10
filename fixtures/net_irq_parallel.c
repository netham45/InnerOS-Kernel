/* Force two guest CPUs to raise the same host-socket IRQ while readiness is
 * drained on any free CPU. A dropped edge leaves poll asleep despite a queued
 * datagram; the finite timeout turns that lost wake into a test failure.
 * Build: cc -O2 -pthread -o net_irq_parallel net_irq_parallel.c
 * Run inside a four-vCPU LKL guest: net_irq_parallel [rounds=1000].
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

static pthread_barrier_t barrier;
static atomic_int failures;
static int rounds;

static void *participant(void *arg)
{
    int cpu = (int)(intptr_t)arg;
    cpu_set_t mask;
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t len = sizeof(addr);
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);

    CPU_ZERO(&mask);
    CPU_SET(cpu, &mask);
    if (fd < 0 || pthread_setaffinity_np(pthread_self(), sizeof(mask), &mask) ||
        bind(fd, (void *)&addr, len) || getsockname(fd, (void *)&addr, &len)) {
        perror("parallel IRQ setup");
        exit(2); /* the other participant would otherwise wait at its barrier */
    }
    for (int i = 0; i < rounds; ++i) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        uint32_t got = 0, seq = (uint32_t)i;

        pthread_barrier_wait(&barrier);
        if (atomic_load(&failures))
            continue;
        if (sendto(fd, &seq, sizeof(seq), 0, (void *)&addr, len) != sizeof(seq) ||
            poll(&pfd, 1, 100) != 1 || !(pfd.revents & POLLIN) ||
            recv(fd, &got, sizeof(got), 0) != sizeof(got) || got != seq) {
            fprintf(stderr, "IRQ_WAKE_LOST cpu=%d round=%d errno=%d\n", cpu, i, errno);
            atomic_fetch_add(&failures, 1);
            continue;
        }
    }
    close(fd);
    return NULL;
}

int main(int argc, char **argv)
{
    pthread_t threads[2];
    int n = argc > 1 ? atoi(argv[1]) : 1000;

    if (n < 1 || pthread_barrier_init(&barrier, NULL, 2))
        return 2;
    rounds = n;
    for (int i = 0; i < 2; ++i)
        if (pthread_create(&threads[i], NULL, participant, (void *)(intptr_t)i))
            return 2;
    for (int i = 0; i < 2; ++i)
        pthread_join(threads[i], NULL);
    pthread_barrier_destroy(&barrier);
    printf("NET_IRQ_PARALLEL %s rounds=%d cpus=0,1 failures=%d\n",
           atomic_load(&failures) ? "FAIL" : "PASS", n, atomic_load(&failures));
    return atomic_load(&failures) ? 1 : 0;
}
