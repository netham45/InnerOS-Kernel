/* Native PS5 scratch-only comparison of swap-cluster stripe widths. */
#include "ps5log.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define FILES 8u
#define WRITERS 3u
#define MB (1024u * 1024u)
#define REGION (8u * MB)              /* writers: [0, 8 MiB), readers: [8, 16 MiB) */
#define CLUSTER (32u * 1024u)         /* guest's measured swap-out cluster */
#define SAMPLES (1u << 17)
#define DURATION_NS UINT64_C(500000000)

struct trial {
    pthread_mutex_t mutex;
    pthread_cond_t ready;
    unsigned waiting;
    int started;
    uint64_t until;
    unsigned next_cluster;
    unsigned stripe;
    unsigned read_block;
    int fd[FILES];
    char *buffers;
    uint32_t *latency_us;
    unsigned read_ops, write_ops[WRITERS];
    int error[WRITERS + 1];
};

struct writer_arg {
    struct trial *trial;
    unsigned slot;
};

static uint64_t tick(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void start(struct trial *t)
{
    pthread_mutex_lock(&t->mutex);
    ++t->waiting;
    pthread_cond_broadcast(&t->ready);
    while (!t->started)
        pthread_cond_wait(&t->ready, &t->mutex);
    pthread_mutex_unlock(&t->mutex);
}

static void *write_clusters(void *arg)
{
    const struct writer_arg *writer = arg;
    struct trial *t = writer->trial;
    const unsigned slot = writer->slot;
    start(t);
    struct iovec vec = { t->buffers + slot * CLUSTER, CLUSTER };
    while (tick() < t->until) {
        const uint64_t cluster = __atomic_fetch_add(&t->next_cluster, 1u, __ATOMIC_RELAXED) %
                                 (FILES * REGION / CLUSTER);
        const uint64_t logical = cluster * CLUSTER;
        const unsigned part = (logical / t->stripe) % FILES;
        const off_t off = (off_t)((logical / (t->stripe * FILES)) * t->stripe +
                                  logical % t->stripe);
        ssize_t n = pwritev(t->fd[part], &vec, 1, off);
        if (n != CLUSTER) {
            t->error[slot] = n < 0 ? errno : EIO;
            break;
        }
        ++t->write_ops[slot];
    }
    return NULL;
}

static void *read_while_writing(void *arg)
{
    struct trial *t = arg;
    start(t);
    struct iovec vec = { t->buffers + WRITERS * CLUSTER, t->read_block };
    while (tick() < t->until && t->read_ops < SAMPLES) {
        const unsigned part = (t->read_ops / 16) % FILES;
        const off_t off = REGION + (off_t)(t->read_ops % (REGION / 65536)) * 65536;
        uint64_t begin = tick();
        ssize_t n = preadv(t->fd[part], &vec, 1, off);
        uint64_t elapsed = tick() - begin;
        if (n != (ssize_t)t->read_block) {
            t->error[WRITERS] = n < 0 ? errno : EIO;
            break;
        }
        t->latency_us[t->read_ops++] = (uint32_t)((elapsed + 999) / 1000);
    }
    return NULL;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static int measure(struct trial *t, unsigned stripe, unsigned block, unsigned writers)
{
    pthread_t threads[WRITERS + 1];
    struct writer_arg args[WRITERS];
    unsigned created = 0;
    int error = 0;
    memset(t->write_ops, 0, sizeof(t->write_ops));
    memset(t->error, 0, sizeof(t->error));
    t->next_cluster = t->read_ops = t->waiting = t->started = 0;
    t->stripe = stripe;
    t->read_block = block;
    for (; created < writers; ++created) {
        args[created] = (struct writer_arg){ t, created };
        if ((error = pthread_create(&threads[created], NULL, write_clusters, &args[created])))
            break;
    }
    if (!error && !(error = pthread_create(&threads[created], NULL, read_while_writing, t)))
        ++created;
    pthread_mutex_lock(&t->mutex);
    while (!error && t->waiting != writers + 1)
        pthread_cond_wait(&t->ready, &t->mutex);
    uint64_t begin = tick();
    t->until = error ? 0 : begin + DURATION_NS;
    t->started = 1;
    pthread_cond_broadcast(&t->ready);
    pthread_mutex_unlock(&t->mutex);
    for (unsigned i = 0; i < created; ++i)
        pthread_join(threads[i], NULL);
    uint64_t finish = tick();
    unsigned writes = 0;
    for (unsigned i = 0; i < writers; ++i)
        writes += t->write_ops[i];
    for (unsigned i = 0; i < WRITERS + 1; ++i)
        if (!error && t->error[i])
            error = t->error[i];
    for (unsigned i = 0; i < FILES; ++i)
        if (fsync(t->fd[i]) && !error)
            error = errno;
    if (t->read_ops)
        qsort(t->latency_us, t->read_ops, sizeof(*t->latency_us), cmp_u32);
    ps5log("stripe_swap stripe=%u cluster=%u writers=%u read=%u write_iops=%llu write_mibps=%.1f read_ops=%u p50_us=%u p99_us=%u max_us=%u errno=%d",
           stripe, CLUSTER, writers, block,
           finish > begin ? (unsigned long long)((uint64_t)writes * UINT64_C(1000000000) / (finish - begin)) : 0,
           finish > begin ? (double)writes * CLUSTER * 1000000000.0 / (finish - begin) / MB : 0.,
           t->read_ops, t->read_ops ? t->latency_us[(t->read_ops - 1) / 2] : 0,
           t->read_ops ? t->latency_us[(t->read_ops * 99u + 99u) / 100u - 1] : 0,
           t->read_ops ? t->latency_us[t->read_ops - 1] : 0, error);
    return error || !writes || !t->read_ops;
}

static void expire(int sig)
{
    static const char message[] = "EXIT 124 stripe probe timed out\n";
    (void)sig;
    ps5log_emergency_write(message, sizeof(message) - 1);
    _exit(124);
}

int main(void)
{
    struct trial t = { .mutex = PTHREAD_MUTEX_INITIALIZER,
                       .ready = PTHREAD_COND_INITIALIZER };
    int result = 1;
    for (unsigned i = 0; i < FILES; ++i)
        t.fd[i] = -1;
    signal(SIGALRM, expire);
    alarm(18);
    if (ps5log_init("host-stripe-probe", 9642) || ps5log_wait_client(15000))
        return 1;
    ps5log_enable_backpressure();
    alarm(45);
    ps5log("BEGIN native stripe study: eight unlinked temporary files; no installed disk opened");
    t.buffers = malloc((WRITERS + 1) * CLUSTER);
    t.latency_us = malloc(SAMPLES * sizeof(*t.latency_us));
    if (!t.buffers || !t.latency_us) {
        ps5log("scratch allocation errno=%d", errno);
        goto out;
    }
    for (unsigned i = 0; i < (WRITERS + 1) * CLUSTER; ++i)
        t.buffers[i] = (char)(i * 167u + 23u);
    for (unsigned i = 0; i < FILES; ++i) {
        char path[] = "/data/inneros/.host-stripe-probe-XXXXXX";
        t.fd[i] = mkstemp(path);
        if (t.fd[i] < 0) {
            ps5log("scratch create part=%u errno=%d", i, errno);
            goto out;
        }
        if (unlink(path)) {
            ps5log("scratch unlink part=%u errno=%d", i, errno);
            goto out;
        }
        struct iovec seed = { t.buffers, CLUSTER };
        for (off_t off = 0; off < 2 * REGION; off += CLUSTER)
            if (pwritev(t.fd[i], &seed, 1, off) != CLUSTER) {
                ps5log("scratch seed part=%u offset=%llu errno=%d", i,
                       (unsigned long long)off, errno);
                goto out;
            }
        if (fsync(t.fd[i])) {
            ps5log("scratch fsync part=%u errno=%d", i, errno);
            goto out;
        }
    }
    result = 0;
    for (unsigned stripe = 65536; stripe <= 1048576; stripe *= 4)
        for (unsigned writers = 1; writers <= 3; writers += 2)
            for (unsigned block = 4096; block <= 65536; block *= 16)
                result |= measure(&t, stripe, block, writers);
    if (!result)
        ps5log("STRIPE STUDY COMPLETE");
out:
    for (unsigned i = 0; i < FILES; ++i)
        if (t.fd[i] >= 0)
            close(t.fd[i]);
    free(t.buffers);
    free(t.latency_us);
    pthread_cond_destroy(&t.ready);
    pthread_mutex_destroy(&t.mutex);
    ps5log("EXIT %d", result);
    ps5log_flush_wait(3000);
    return result;
}
