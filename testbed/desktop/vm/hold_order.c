/* Preloaded into the compositor by drive.py for check.py --force-order: gpud's replies are held so that the core meets, again and again, the order
 * that froze KWin at login (fixed by be542d5451). The guest creates a query buffer, gives it its pages, attaches it to KWin's context and submits a
 * stream that names it, while an earlier stream of KWin still owes its status:
 *   0x102 RESOURCE_CREATE_GLOBAL    held 5 to 20 ms: the pages, the attach and the stream queue up behind it
 *   0x109 GET_LAST_SUBMIT_STATUS    while a create is held: until the pages arrive (or 80 ms), then 0 to 300 us more, so that it reaches the core after
 *                                   the attach was parked and before the stream is taken
 *   0x10a RESOURCE_ATTACH_RUNS      held 20 to 80 ms: the attach stays parked
 * Each reply sleeps on its own connection's thread, outside gpud's locks. $TB_HOLD_LOG gets a line for every 0x109 let go because of a 0x10a:
 * CLOCK_MONOTONIC in ms (gpud.log's clock), the connection's descriptor, the microseconds. */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static ssize_t (*next_send)(int, const void *, size_t, int);
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pages = PTHREAD_COND_INITIALIZER;
static uint64_t pages_seen;
static unsigned creates_held;
static int log_fd = -1;

__attribute__((constructor)) static void setup(void)
{
    next_send = (ssize_t (*)(int, const void *, size_t, int))dlsym(RTLD_NEXT, "send");
    const char *path = getenv("TB_HOLD_LOG");
    if (path)
        log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
}

static void nap(uint32_t us)
{
    const struct timespec t = { us / 1000000, (long)(us % 1000000) * 1000 };
    nanosleep(&t, NULL);
}

static uint32_t between(uint32_t low, uint32_t high) { return low + arc4random_uniform(high - low + 1); }

static void hold_status(int fd)
{
    struct timespec end;
    clock_gettime(CLOCK_REALTIME, &end);
    end.tv_nsec += 80000000;
    if (end.tv_nsec >= 1000000000) { end.tv_nsec -= 1000000000; end.tv_sec++; }
    pthread_mutex_lock(&lock);
    const uint64_t seen = pages_seen;
    const int tied = creates_held != 0;
    while (tied && pages_seen == seen && pthread_cond_timedwait(&pages, &lock, &end) != ETIMEDOUT) {}
    const int arrived = pages_seen != seen;
    pthread_mutex_unlock(&lock);
    if (!arrived)
        return;
    const uint32_t us = between(0, 300);
    if (us)
        nap(us);
    struct timespec now;
    char line[64];
    clock_gettime(CLOCK_MONOTONIC, &now);
    const int n = snprintf(line, sizeof(line), "%lld %d %u\n", (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000, fd, us);
    if (log_fd >= 0 && write(log_fd, line, (size_t)n) != n) {}
}

ssize_t send(int fd, const void *data, size_t bytes, int flags)
{
    const uint32_t *head = data;                    /* words, command: a reply's head goes out by itself */
    if (bytes == 8 && head[0] == 1 && head[1] == 0x102) {
        pthread_mutex_lock(&lock);
        creates_held++;
        pthread_mutex_unlock(&lock);
        nap(between(5000, 20000));
        const ssize_t sent = next_send(fd, data, bytes, flags);
        pthread_mutex_lock(&lock);
        creates_held--;
        pthread_mutex_unlock(&lock);
        return sent;
    }
    if (bytes == 8 && head[0] == 1 && head[1] == 0x109)
        hold_status(fd);
    if (bytes == 8 && head[0] == 1 && head[1] == 0x10a) {
        pthread_mutex_lock(&lock);
        pages_seen++;
        pthread_cond_broadcast(&pages);
        pthread_mutex_unlock(&lock);
        nap(between(20000, 80000));
    }
    return next_send(fd, data, bytes, flags);
}
