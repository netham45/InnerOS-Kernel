/* Bounded native PS5 filesystem comparison; never opens an installed image. */
#include "ps5log.h"

#include <aio.h>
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
#define JOBS 8
#define FILES 8
#define MAX_BLOCK (4u << 20)
#define REGION (8u << 20)
#define TRIAL_NS UINT64_C(500000000)
#define HIST 32
#define READ_SAMPLES (1u << 18)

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
    int fd, error;
    unsigned block;
    off_t base, last;
    unsigned stride;
    unsigned offset_shift;             /* isolate 4 KiB writes inside a 64 KiB BFS block */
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
    const size_t stride = j->stride;
    const uint32_t mask = REGION / stride - 1;
    uint64_t until, done;

    pthread_mutex_lock(&t->mutex);
    t->ready++;
    pthread_cond_broadcast(&t->wake);
    while (!t->go)
        pthread_cond_wait(&t->wake, &t->mutex);
    until = t->until;
    pthread_mutex_unlock(&t->mutex);
    for (done = now(); done < until;) {
        const off_t off = j->base + (off_t)(step(&j->random) & mask) * stride + j->offset_shift;
        const uint64_t start = now();
        ssize_t n = pwritev(j->fd, &j->vec, 1, off);
        const int e = errno;
        done = now();
        if (n != (ssize_t)j->block) {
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

struct read_job {
    struct trial *trial;
    struct iovec vec;
    uint32_t *latency_us;
    unsigned block, ops;
    int fd, error;
    uint64_t done_ns;
};

/* Read a separate, pre-seeded region of file A, so only the vnode and host
 * storage path contend with the streaming writer, not the data extent. */
static void *
read_worker(void *arg)
{
    struct read_job *j = arg;
    struct trial *t = j->trial;
    uint64_t until, done;

    pthread_mutex_lock(&t->mutex);
    t->ready++;
    pthread_cond_broadcast(&t->wake);
    while (!t->go)
        pthread_cond_wait(&t->wake, &t->mutex);
    until = t->until;
    pthread_mutex_unlock(&t->mutex);
    for (done = now(); done < until;) {
        const off_t off = 7 * REGION + (off_t)(j->ops % (REGION / 65536)) * 65536;
        const uint64_t start = now();
        ssize_t n = preadv(j->fd, &j->vec, 1, off);
        const int e = errno;
        done = now();
        if (n != (ssize_t)j->block || j->ops == READ_SAMPLES) {
            j->error = n < 0 ? e : n != (ssize_t)j->block ? EIO : EOVERFLOW;
            break;
        }
        j->latency_us[j->ops++] = (uint32_t)((done - start + 999) / 1000);
    }
    j->done_ns = done;
    return NULL;
}

static int
compare_u32(const void *a, const void *b)
{
    uint32_t lhs = *(const uint32_t *)a, rhs = *(const uint32_t *)b;
    return (lhs > rhs) - (lhs < rhs);
}

/* Buffered preadv on file A against 0/1/2/3 pwritev threads; each thread
 * writes its own 8 MiB extent on either A (same vnode) or B (different vnode).
 * READ_SAMPLES fits in one of the unused 1 MiB scratch buffer slots. */
static int
run_read_contention(const int fd[FILES], const int *independent, unsigned read_block,
                    unsigned write_block, unsigned writers, int same_file, char *buffers)
{
    struct trial t = { .mutex = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER };
    struct job jobs[3] = {0};
    struct read_job reader = {
        .trial = &t, .fd = independent ? independent[0] : fd[0], .block = read_block,
        .vec = { buffers + 3 * MAX_BLOCK, read_block },
        .latency_us = (uint32_t *)(buffers + 4 * MAX_BLOCK),
    };
    pthread_t threads[4];
    uint64_t start, finish;
    unsigned created = 0, write_ops = 0;
    int error = 0;

    for (; created < writers; created++) {
        struct job *j = &jobs[created];
        j->trial = &t;
        j->vec = (struct iovec){ buffers + created * MAX_BLOCK, write_block };
        j->block = write_block;
        j->base = (off_t)created * REGION;
        j->stride = write_block;
        j->fd = independent ? independent[created + 1] : fd[same_file ? 0 : 1];
        j->random = 0x1263b9a4u + created;
        error = pthread_create(&threads[created], NULL, write_worker, j);
        if (error)
            break;
    }
    if (!error) {
        error = pthread_create(&threads[created], NULL, read_worker, &reader);
        if (!error)
            created++;
    }
    pthread_mutex_lock(&t.mutex);
    while (!error && t.ready != writers + 1)
        pthread_cond_wait(&t.wake, &t.mutex);
    start = now();
    t.until = error ? 0 : start + TRIAL_NS;
    t.go = 1;
    pthread_cond_broadcast(&t.wake);
    pthread_mutex_unlock(&t.mutex);
    finish = start;
    for (unsigned i = 0; i < created; i++)
        pthread_join(threads[i], NULL);
    if (!error)
        error = reader.error;
    finish = reader.done_ns > start ? reader.done_ns : start;
    for (unsigned i = 0; i < writers; i++) {
        if (!error)
            error = jobs[i].error;
        write_ops += jobs[i].ops;
        if (jobs[i].done_ns > finish)
            finish = jobs[i].done_ns;
    }
    pthread_cond_destroy(&t.wake);
    pthread_mutex_destroy(&t.mutex);
    if (reader.ops)
        qsort(reader.latency_us, reader.ops, sizeof(reader.latency_us[0]), compare_u32);
    ps5log("read_contend read=%u write=%u writers=%u same=%d newopen=%d ops=%u p50_us=%u p99_us=%u max_us=%u write_iops=%llu errno=%d",
        read_block, write_block, writers, same_file, independent != NULL, reader.ops,
        reader.ops ? reader.latency_us[(reader.ops - 1) / 2] : 0,
        reader.ops ? reader.latency_us[(reader.ops * 99u + 99u) / 100u - 1] : 0,
        reader.ops ? reader.latency_us[reader.ops - 1] : 0,
        finish > start ? (ull)((uint64_t)write_ops * UINT64_C(1000000000) / (finish - start)) : 0,
        error);
    return error || !reader.ops;
}

static int
not_supported(int e)
{
    return e == EINVAL || e == EOPNOTSUPP || e == ENOSYS;
}

static int
run_trial(const int fd[FILES], unsigned block, unsigned stride, unsigned shift,
          unsigned files, unsigned threads, int direct, int same_inode, char *buffers)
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
        j->block = block;
        j->base = (off_t)(same_inode ? created : created / files) * REGION;
        j->stride = stride;
        j->offset_shift = shift;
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
        ps5log("write block=%u stride=%u shift=%u files=%u threads=%u direct=%d ops=%u errno=%d status=%s",
            block, stride, shift, files, threads, direct, ops, error,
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
    ps5log("write block=%u stride=%u shift=%u files=%u threads=%u direct=%d newopen=%d ops=%u iops=%llu mean_us=%llu p99_us_le=%llu fsync_us=%llu errno=%d",
        block, stride, shift, files, threads, direct, same_inode, ops,
        (ull)((uint64_t)ops * UINT64_C(1000000000) / wall),
        (ull)(sum / ops / 1000), (ull)((UINT64_C(1) << p99) - 1), (ull)(flush_ns / 1000), error);
    return error != 0;
}

/* AIO batches unrelated file offsets; unlike pwritev this does not turn them
 * into one write.  Each 4 KiB buffer stays alive until aio_return(). */
static int
run_nonadjacent_aio(int fd, unsigned depth, char *buffers)
{
    struct aiocb requests[JOBS];
    off_t offsets[JOBS];
    uint64_t start = now(), finish = start;
    unsigned ops = 0, batches = 0;
    int error = 0;

    while (finish - start < TRIAL_NS) {
        unsigned submitted = 0;

        memset(requests, 0, sizeof(requests));
        for (unsigned i = 0; i < depth; i++) {
            offsets[i] = (off_t)((batches * JOBS + i) % (REGION / 65536)) * 65536;
            requests[i].aio_fildes = fd;
            requests[i].aio_offset = offsets[i];
            requests[i].aio_buf = buffers + i * MAX_BLOCK;
            requests[i].aio_nbytes = 4096;
            if (aio_write(&requests[i]) != 0) {
                error = errno;
                break;
            }
            submitted++;
        }
        for (unsigned i = 0; i < submitted; i++) {
            int result;
            ssize_t written;

            while ((result = aio_error(&requests[i])) == EINPROGRESS) {
                const struct aiocb *one = &requests[i];

                if (aio_suspend(&one, 1, NULL) != 0 && errno != EINTR && !error)
                    error = errno;          /* drain every accepted request before reusing its buffer */
            }
            written = aio_return(&requests[i]);
            if (result == 0 && written == 4096)
                ops++;
            else if (!error)
                error = result != 0 ? result : EIO;
        }
        batches++;
        finish = now();
        if (error)
            break;
    }
    if (!error && fsync(fd) != 0)
        error = errno;
    for (unsigned i = 0; !error && i < depth; i++) {
        char *data = buffers + i * MAX_BLOCK;

        if (!batches || pread(fd, buffers + JOBS * MAX_BLOCK, 4096, offsets[i]) != 4096 ||
            memcmp(data, buffers + JOBS * MAX_BLOCK, 4096) != 0)
            error = EIO;
    }
    ps5log("aio nonadjacent=1 depth=%u block=4096 stride=65536 ops=%u batches=%u iops=%llu errno=%d status=%s",
        depth, ops, batches, finish > start ? (ull)((uint64_t)ops * UINT64_C(1000000000) / (finish - start)) : 0,
        error, !ops && not_supported(error) ? "UNSUPPORTED" : error ? "ERROR" : "OK");
    return error != 0 && !(ops == 0 && not_supported(error));
}

static int
open_scratch(int *normal, int *direct, int *independent)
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
    if (independent != NULL)
        for (unsigned i = 0; i <= JOBS; i++) {
            independent[i] = open(path, O_RDWR | O_NOFOLLOW);
            if (independent[i] < 0) {
                ps5log("scratch newopen=%u errno=%d", i, errno);
                error = 1;
                break;
            }
        }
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
    int fd[2][FILES];
    int independent[JOBS + 1];
    void *buffers = NULL;
    struct statfs fs;
    int status = 1;
    uint32_t rng = 0xb28710d3u;

    for (unsigned mode = 0; mode < 2; mode++)
        for (unsigned i = 0; i < FILES; i++)
            fd[mode][i] = -1;
    for (unsigned i = 0; i <= JOBS; i++)
        independent[i] = -1;

    signal(SIGALRM, expire);
    alarm(18);
    if (ps5log_init("host-bfs-probe", LOG_PORT) != 0 || ps5log_wait_client(15000) != 0)
        return 1;
    ps5log_enable_backpressure();
    alarm(105);
    ps5log("BEGIN host-bfs-probe: native pwritev and optional AIO on fully written disposable files; no guest disk");
    if (posix_memalign(&buffers, MAX_BLOCK, (JOBS + 1) * MAX_BLOCK) != 0) {
        ps5log("scratch buffer allocation failed");
        goto out;
    }
    for (unsigned i = 0; i < JOBS * MAX_BLOCK / sizeof(uint32_t); i++)
        ((uint32_t *)buffers)[i] = step(&rng); /* fault in buffers before timing */
    for (unsigned i = 0; i < FILES; i++) {
        if (open_scratch(&fd[0][i], &fd[1][i], i == 0 ? independent : NULL) != 0)
            goto out;
        struct iovec vec = { buffers, MAX_BLOCK };
        const off_t seeded_bytes = i < 2 ? (off_t)(JOBS * REGION) : REGION;
        for (off_t off = 0; off < seeded_bytes; off += MAX_BLOCK) {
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
    static const unsigned blocks[] = {4096, 65536, 1u << 20, 4u << 20};
    static const unsigned depths[] = {1, 3, 8};
    for (unsigned size = 0; size < sizeof(blocks) / sizeof(blocks[0]); size++)
        for (unsigned alignment = 0; alignment < (blocks[size] == 4096 ? 3u : 1u); alignment++)
            for (unsigned mode = 0; mode < 2; mode++) {
                if (fd[mode][0] < 0)
                    continue;
                const unsigned stride = alignment ? 65536 : blocks[size];
                const unsigned shift = alignment == 2 ? 4096 : 0;
                for (unsigned d = 0; d < sizeof(depths) / sizeof(depths[0]); d++)
                    status |= run_trial(fd[mode], blocks[size], stride, shift, 1, depths[d], (int)mode, 0, buffers);
                if (fd[mode][1] >= 0)
                    status |= run_trial(fd[mode], blocks[size], stride, shift, 2, 8, (int)mode, 0, buffers);
                if (fd[mode][FILES - 1] >= 0)
                    status |= run_trial(fd[mode], blocks[size], stride, shift, FILES, 8, (int)mode, 0, buffers);
            }
    /* Same inode, independent open() handles. Unlike dup(), these obtain
     * distinct file descriptions and distinguish per-fd from per-vnode locks. */
    if (!status)
        for (unsigned block = 4096; block <= 65536; block *= 16)
            for (unsigned threads = 1; threads <= 8; threads = threads == 1 ? 3 : 8) {
                status |= run_trial(independent + 1, block, block, 0, JOBS,
                                    threads, 0, 1, buffers);
                if (threads == 8)
                    break;
            }
    /* Keep this buffered, matching the image-file host descriptor. The reader
     * touches a disjoint seeded extent; A/B distinguishes vnode serialization
     * from whole-filesystem or device congestion. */
    if (!status)
        for (unsigned read_size = 4096; read_size <= 65536; read_size *= 16) {
            status |= run_read_contention(fd[0], NULL, read_size, 32768, 0, 1, buffers);
            for (unsigned write_size = 32768; write_size <= 1048576; write_size *= 32)
                for (unsigned writers = 1; writers <= 3; writers++)
                    for (unsigned same = 0; same < 2; same++)
                        status |= run_read_contention(fd[0], NULL, read_size, write_size,
                                                      writers, (int)same, buffers);
            for (unsigned write_size = 32768; write_size <= 1048576; write_size *= 32)
                for (unsigned writers = 1; writers <= 3; writers++)
                    status |= run_read_contention(fd[0], independent, read_size, write_size,
                                                  writers, 1, buffers);
        }
    if (!status) {
        status |= run_nonadjacent_aio(fd[0][0], 1, buffers);
        status |= run_nonadjacent_aio(fd[0][0], 3, buffers);
        status |= run_nonadjacent_aio(fd[0][0], 8, buffers);
    }
    if (!status)
        ps5log("BFS scratch probe complete");
out:
    for (unsigned mode = 0; mode < 2; mode++)
        for (unsigned i = 0; i < FILES; i++)
            if (fd[mode][i] >= 0)
                close(fd[mode][i]);
    for (unsigned i = 0; i <= JOBS; i++)
        if (independent[i] >= 0)
            close(independent[i]);
    free(buffers);
    ps5log("EXIT %d", status);
    ps5log_flush_wait(3000);
    return status;
}
