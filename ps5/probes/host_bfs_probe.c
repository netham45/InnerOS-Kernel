/* Bounded native PS5 filesystem comparison; never opens an installed image. */
#include "ps5log.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define LOG_PORT 9642
#define JOBS 4
#define FILES 2
#define MAX_BLOCK (64u << 10)
#define REGION (8u << 20)
#define TRIAL_NS UINT64_C(2000000000)
#define HIST 32

typedef unsigned long long ull;

struct trial {
    pthread_mutex_t mutex;
    pthread_cond_t wake;
    int go;
    unsigned ready;
    uint64_t until;
};

struct job {
    struct trial *trial;
    struct iovec vec;
    off_t base, last;
    int fd, error;
    uint32_t random, ops, hist[HIST];
    uint64_t sum_ns, done_ns;
};

static uint64_t
now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (unsigned long)ts.tv_nsec;
}

static uint32_t
step(uint32_t *key)
{
    uint32_t x = *key;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return *key = x;
}

static void *
write_worker(void *arg)
{
    struct job *j = arg;
    struct trial *t = j->trial;
    const size_t block = j->vec.iov_len;
    const uint32_t mask = REGION / block - 1;
    uint64_t until, done;

    pthread_mutex_lock(&t->mutex);
    t->ready++;
    pthread_cond_broadcast(&t->wake);
    while (!t->go)
        pthread_cond_wait(&t->wake, &t->mutex);
    until = t->until;
    pthread_mutex_unlock(&t->mutex);
    for (done = now(); done < until;) {
        const off_t off = j->base + (off_t)(step(&j->random) & mask) * block;
        const uint64_t start = now();
        ssize_t n = pwritev(j->fd, &j->vec, 1, off);
        const int e = errno;
        done = now();
        if (n != (ssize_t)block) {
            j->error = n < 0 ? e : EIO;
            break;
        }
        uint64_t ns = done - start;
        uint32_t us = ns / 1000;
        unsigned bin = us ? 32u - (unsigned)__builtin_clz(us) : 0;
        j->hist[bin < HIST ? bin : HIST - 1]++;
        j->sum_ns += ns;
        j->last = off;
        j->ops++;
    }
    j->done_ns = done;
    return NULL;
}

static int
not_supported(int e)
{
    return e == EINVAL || e == EOPNOTSUPP || e == ENOSYS;
}

static int
run_trial(const int fd[FILES], unsigned block, unsigned files, unsigned threads, int direct, char *buffers)
{
    struct trial t = { .mutex = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER };
    struct job jobs[JOBS] = {0};
    pthread_t workers[JOBS];
    uint32_t hist[HIST] = {0}, ops = 0;
    uint64_t start, finish, sum = 0;
    int error = 0;
    unsigned created = 0;

    for (; created < threads; created++) {
        struct job *j = &jobs[created];
        j->trial = &t;
        j->vec = (struct iovec){ buffers + created * MAX_BLOCK, block };
        j->base = (off_t)created * REGION; /* disjoint regions, even on a shared fd */
        j->fd = fd[created % files];
        ((uint32_t *)j->vec.iov_base)[0] += block + files * 2 + threads * 8 + (unsigned)direct;
        j->random = 0xaf3051b3u + created;
        error = pthread_create(&workers[created], NULL, write_worker, j);
        if (error)
            break;
    }
    pthread_mutex_lock(&t.mutex);
    while (!error && t.ready != threads)
        pthread_cond_wait(&t.wake, &t.mutex);
    start = now();
    t.until = error ? 0 : start + TRIAL_NS;
    t.go = 1;
    pthread_cond_broadcast(&t.wake);
    pthread_mutex_unlock(&t.mutex);
    finish = start;
    for (unsigned i = 0; i < created; i++) {
        struct job *j = &jobs[i];
        pthread_join(workers[i], NULL);
        if (error == 0)
            error = j->error;
        if (j->done_ns > finish)
            finish = j->done_ns;
        sum += j->sum_ns;
        ops += j->ops;
        for (unsigned b = 0; b < HIST; b++)
            hist[b] += j->hist[b];
    }
    pthread_cond_destroy(&t.wake);
    pthread_mutex_destroy(&t.mutex);
    if (error || !ops) {
        ps5log("write block=%u files=%u threads=%u direct=%d ops=%u errno=%d status=%s",
            block, files, threads, direct, ops, error,
            direct && !ops && created == threads && not_supported(error) ? "UNSUPPORTED" : "ERROR");
        return direct && !ops && created == threads && not_supported(error) ? 0 : 1;
    }
    unsigned p99 = 0;
    uint32_t seen = hist[0];
    while (p99 + 1 < HIST && (uint64_t)seen * 100 < (uint64_t)ops * 99)
        seen += hist[++p99];
    const uint64_t wall = finish - start;
    const uint64_t drain = now();
    for (unsigned i = 0; i < files; i++)
        if (fsync(fd[i]) != 0 && !error)
            error = errno;
    const uint64_t flush_ns = now() - drain;
    for (unsigned i = 0; !error && i < created; i++) {
        struct job *j = &jobs[i];
        struct iovec readback = { buffers + JOBS * MAX_BLOCK, block };
        if (!j->ops || preadv(j->fd, &readback, 1, j->last) != (ssize_t)block ||
            memcmp(readback.iov_base, j->vec.iov_base, block) != 0)
            error = EIO;
    }
    ps5log("write block=%u files=%u threads=%u direct=%d ops=%u iops=%llu mean_us=%llu p99_us_le=%llu fsync_us=%llu errno=%d",
        block, files, threads, direct, ops, (ull)((uint64_t)ops * UINT64_C(1000000000) / wall),
        (ull)(sum / ops / 1000), (ull)((UINT64_C(1) << p99) - 1), (ull)(flush_ns / 1000), error);
    return error != 0;
}

static int
open_scratch(int *normal, int *direct)
{
    char path[] = "/data/inneros/.host-bfs-probe-XXXXXX";
    int error = 0;

    *normal = mkstemp(path);
    if (*normal < 0) {
        ps5log("scratch create errno=%d", errno);
        return 1;
    }
    *direct = open(path, O_RDWR | O_DIRECT | O_NOFOLLOW);
    int direct_error = *direct < 0 ? errno : 0;
    if (unlink(path) != 0) {
        ps5log("scratch unlink errno=%d", errno);
        return 1;
    }
    if (*direct >= 0) {
        int flags = fcntl(*direct, F_GETFL);
        if (flags < 0 || !(flags & O_DIRECT)) {
            ps5log("direct F_GETFL flags=%#x; not comparing a silent buffered fallback", flags);
            close(*direct);
            *direct = -1;
            if (flags < 0)
                error = 1;
        }
    } else {
        ps5log("direct open errno=%d status=%s", direct_error, not_supported(direct_error) ? "UNSUPPORTED" : "ERROR");
        error = !not_supported(direct_error);
    }
    return error;
}

static void
expire(int sig)
{
    static const char msg[] = "EXIT 124 alarm\n";
    (void)sig;
    ps5log_emergency_write(msg, sizeof(msg) - 1);
    _exit(124);
}

int
main(void)
{
    int fd[2][FILES] = {{-1, -1}, {-1, -1}};
    void *buffers = NULL;
    struct statfs fs;
    int status = 1;
    uint32_t rng = 0xb28710d3u;

    signal(SIGALRM, expire);
    alarm(18);
    if (ps5log_init("host-bfs-probe", LOG_PORT) != 0 || ps5log_wait_client(15000) != 0)
        return 1;
    ps5log_enable_backpressure();
    alarm(52);
    ps5log("BEGIN host-bfs-probe: native userspace pwritev on disposable files; no guest disk");
    if (posix_memalign(&buffers, MAX_BLOCK, (JOBS + 1) * MAX_BLOCK) != 0) {
        ps5log("scratch buffer allocation failed");
        goto out;
    }
    for (unsigned i = 0; i < JOBS * MAX_BLOCK / sizeof(uint32_t); i++)
        ((uint32_t *)buffers)[i] = step(&rng); /* fault in buffers before timing */
    for (unsigned i = 0; i < FILES; i++) {
        if (open_scratch(&fd[0][i], &fd[1][i]) != 0)
            goto out;
        struct iovec vec = { buffers, MAX_BLOCK };
        for (off_t off = 0; off < (off_t)(JOBS * REGION); off += MAX_BLOCK) {
            if (pwritev(fd[0][i], &vec, 1, off) != (ssize_t)MAX_BLOCK) {
                ps5log("seed file=%u errno=%d", i, errno);
                goto out;
            }
        }
        if (fsync(fd[0][i]) != 0) {
            ps5log("seed fsync file=%u errno=%d", i, errno);
            goto out;
        }
    }
    if (fstatfs(fd[0][0], &fs) != 0) {
        ps5log("scratch fstatfs errno=%d", errno);
        goto out;
    }
    ps5log("scratch type=%s bsize=%llu iosize=%llu normal_flags=%#x direct_flags=%#x",
        fs.f_fstypename, (ull)fs.f_bsize, (ull)fs.f_iosize, fcntl(fd[0][0], F_GETFL),
        fd[1][0] < 0 ? 0 : fcntl(fd[1][0], F_GETFL));
    status = 0;
    for (unsigned block = 4096; block <= MAX_BLOCK; block *= 16)
        for (unsigned mode = 0; mode < 2; mode++) {
            if (fd[mode][0] < 0)
                continue;
            status |= run_trial(fd[mode], block, 1, 1, (int)mode, buffers);
            status |= run_trial(fd[mode], block, 1, JOBS, (int)mode, buffers);
            if (fd[mode][1] >= 0)
                status |= run_trial(fd[mode], block, 2, JOBS, (int)mode, buffers);
        }
    if (!status)
        ps5log("BFS scratch probe complete");
out:
    for (unsigned mode = 0; mode < 2; mode++)
        for (unsigned i = 0; i < FILES; i++)
            if (fd[mode][i] >= 0)
                close(fd[mode][i]);
    free(buffers);
    ps5log("EXIT %d", status);
    ps5log_flush_wait(3000);
    return status;
}
