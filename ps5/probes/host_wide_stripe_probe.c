/* Scratch-only PS5 BFS scaling check for concurrent 64 KiB stripe writes. */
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

#define PARTS 16u
#define BLOCK 65536u
#define REGION (8u * 1024u * 1024u)
#define TRIAL_NS UINT64_C(500000000)

struct trial {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    unsigned ready, go;
    uint64_t until;
    int fd[PARTS];
    char *data;
    uint64_t ops[PARTS], elapsed[PARTS];
    int error[PARTS];
};

struct writer {
    struct trial *trial;
    unsigned part;
};

static uint64_t tick(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + t.tv_nsec;
}

static void *run_writer(void *arg)
{
    struct writer *w = arg;
    struct trial *t = w->trial;
    const unsigned part = w->part;
    struct iovec v = { t->data + part * BLOCK, BLOCK };
    uint64_t end;
    unsigned slot = 0;

    pthread_mutex_lock(&t->lock);
    ++t->ready;
    pthread_cond_broadcast(&t->wake);
    while (!t->go)
        pthread_cond_wait(&t->wake, &t->lock);
    end = t->until;
    pthread_mutex_unlock(&t->lock);
    while (tick() < end) {
        const off_t off = (off_t)(slot++ % (REGION / BLOCK)) * BLOCK;
        uint64_t begin = tick();
        ssize_t n = pwritev(t->fd[part], &v, 1, off);
        t->elapsed[part] += tick() - begin;
        if (n != BLOCK) {
            t->error[part] = n < 0 ? errno : EIO;
            break;
        }
        ++t->ops[part];
    }
    return NULL;
}

static int measure(struct trial *t, unsigned parts)
{
    pthread_t threads[PARTS];
    struct writer writers[PARTS];
    unsigned created = 0;
    int error = 0;
    uint64_t begin, finish, ops = 0, elapsed = 0;

    t->ready = t->go = 0;
    memset(t->ops, 0, sizeof(t->ops));
    memset(t->elapsed, 0, sizeof(t->elapsed));
    memset(t->error, 0, sizeof(t->error));
    for (; created < parts; ++created) {
        writers[created] = (struct writer){ t, created };
        error = pthread_create(&threads[created], NULL, run_writer, &writers[created]);
        if (error)
            break;
    }
    pthread_mutex_lock(&t->lock);
    while (!error && t->ready != parts)
        pthread_cond_wait(&t->wake, &t->lock);
    begin = tick();
    t->until = error ? 0 : begin + TRIAL_NS;
    t->go = 1;
    pthread_cond_broadcast(&t->wake);
    pthread_mutex_unlock(&t->lock);
    for (unsigned i = 0; i < created; ++i)
        pthread_join(threads[i], NULL);
    finish = tick();
    for (unsigned i = 0; i < parts; ++i) {
        if (!error && t->error[i])
            error = t->error[i];
        ops += t->ops[i];
        elapsed += t->elapsed[i];
        if (fsync(t->fd[i]) && !error)
            error = errno;
    }
    ps5log("wide_stripe parts=%u block=%u ops=%llu mibps=%.1f avg_us=%llu errno=%d",
           parts, BLOCK, (unsigned long long)ops,
           finish > begin ? (double)ops * BLOCK * 1000000000.0 / (finish - begin) / (1024 * 1024) : 0.,
           ops ? (unsigned long long)(elapsed / ops / 1000) : 0, error);
    return error || !ops;
}

static void expire(int sig)
{
    static const char message[] = "EXIT 124 wide stripe probe timed out\n";
    (void)sig;
    ps5log_emergency_write(message, sizeof(message) - 1);
    _exit(124);
}

int main(void)
{
    struct trial t = { .lock = PTHREAD_MUTEX_INITIALIZER,
                       .wake = PTHREAD_COND_INITIALIZER };
    int result = 1;
    for (unsigned i = 0; i < PARTS; ++i)
        t.fd[i] = -1;
    signal(SIGALRM, expire);
    alarm(18);
    if (ps5log_init("host-wide-stripe-probe", 9642) || ps5log_wait_client(15000))
        return 1;
    ps5log_enable_backpressure();
    alarm(45);
    ps5log("BEGIN wide stripe: 1/2/4/8/16 distinct unlinked temporary files; no installed image opened");
    t.data = malloc(PARTS * BLOCK);
    if (!t.data) {
        ps5log("scratch allocation errno=%d", errno);
        goto out;
    }
    for (unsigned i = 0; i < PARTS * BLOCK; ++i)
        t.data[i] = (char)(i * 167u + 23u);
    for (unsigned i = 0; i < PARTS; ++i) {
        char path[] = "/data/inneros/.host-wide-stripe-probe-XXXXXX";
        t.fd[i] = mkstemp(path);
        if (t.fd[i] < 0 || unlink(path)) {
            ps5log("scratch create/unlink part=%u errno=%d", i, errno);
            goto out;
        }
        struct iovec seed = { t.data + i * BLOCK, BLOCK };
        for (off_t off = 0; off < REGION; off += BLOCK)
            if (pwritev(t.fd[i], &seed, 1, off) != BLOCK) {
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
    for (unsigned n = 1; n <= PARTS; n *= 2)
        result |= measure(&t, n);
    if (!result)
        ps5log("WIDE STRIPE STUDY COMPLETE");
out:
    for (unsigned i = 0; i < PARTS; ++i)
        if (t.fd[i] >= 0)
            close(t.fd[i]);
    free(t.data);
    pthread_cond_destroy(&t.wake);
    pthread_mutex_destroy(&t.lock);
    ps5log("EXIT %d", result);
    ps5log_flush_wait(3000);
    return result;
}
