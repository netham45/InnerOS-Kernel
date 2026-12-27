/* SPDX-License-Identifier: GPL-2.0 */
/* Ten threads on one lock that is held for about a microsecond (scripts/core-lock-bench.py): what a wait costs, how much gets through, who starves.
 * Every phase checks the data the lock guards and must end: a lost wakeup leaves a thread asleep and the alarm ends the run. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define THREADS 10
#define SAMPLES 200000

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER, pi_mutex;
static _Atomic int word;                        /* 0 free, 1 taken, 2 taken and somebody may sleep: no owner in memory */
static unsigned long guarded[8];                /* only touched under the lock */
static _Atomic int stop;
static int hold_ns, hold_sleep_us, kind, weak_holder, between_ns = 2000;
static pthread_barrier_t gate;
static struct worker { pthread_t id; unsigned long n, slow; uint32_t *ns; int index; } workers[THREADS];

static uint64_t now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void busy(uint64_t ns)
{
    uint64_t end = now() + ns;

    while (now() < end)
        ;
}

static void word_lock(void)
{
    int free_ = 0;

    if (atomic_compare_exchange_strong(&word, &free_, 1))
        return;
    while (atomic_exchange(&word, 2) != 0)      /* Mesa's simple_mtx: a shared FUTEX_WAIT_BITSET */
        syscall(SYS_futex, &word, FUTEX_WAIT_BITSET, 2, NULL, NULL, FUTEX_BITSET_MATCH_ANY);
}

static void word_unlock(void)
{
    if (atomic_exchange(&word, 0) == 2)
        syscall(SYS_futex, &word, FUTEX_WAKE, 1, NULL, NULL, 0);
}

static int try_lock(void)
{
    int free_ = 0;

    return kind == 0 ? pthread_mutex_trylock(&mutex) == 0 : kind == 2 ? pthread_mutex_trylock(&pi_mutex) == 0 : atomic_compare_exchange_strong(&word, &free_, 1);
}
static void lock(void) { if (kind == 0) pthread_mutex_lock(&mutex); else if (kind == 2) pthread_mutex_lock(&pi_mutex); else word_lock(); }
static void unlock(void) { if (kind == 0) pthread_mutex_unlock(&mutex); else if (kind == 2) pthread_mutex_unlock(&pi_mutex); else word_unlock(); }

static void *work(void *arg)
{
    struct worker *w = arg;
    unsigned i;

    if (weak_holder && w->index == 0) {
        struct sched_param p = { 0 };

        pthread_setschedparam(pthread_self(), SCHED_IDLE, &p);
    }
    pthread_barrier_wait(&gate);
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        if (!try_lock()) {
            uint64_t t = now();

            lock();
            t = now() - t;
            if (w->slow < SAMPLES)
                w->ns[w->slow] = t > UINT32_MAX ? UINT32_MAX : (uint32_t)t;
            w->slow++;
        }
        for (i = 0; i < 8; i++)
            guarded[i]++;
        if (hold_sleep_us)
            usleep((useconds_t)hold_sleep_us);
        else
            busy((uint64_t)hold_ns);
        unlock();
        w->n++;
        busy((uint64_t)between_ns);
    }
    return NULL;
}

static int by_value(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

    return (x > y) - (x < y);
}

static void phase(const char *name, int which, int ns, int sleep_us, int weak, unsigned seconds)
{
    static uint32_t all[THREADS * SAMPLES];
    unsigned long total = 0, least = ~0ul, most = 0, slow = 0, waited_ms, cpu_ms;
    uint64_t t0, dt, sum = 0;
    struct rusage before, after;
    size_t n = 0, i;
    int ok = 1;

    kind = which; hold_ns = ns; hold_sleep_us = sleep_us; weak_holder = weak;
    memset(guarded, 0, sizeof(guarded));
    atomic_store(&stop, 0);
    alarm(seconds + 60);
    pthread_barrier_init(&gate, NULL, THREADS + 1);
    for (i = 0; i < THREADS; i++) {
        workers[i].n = workers[i].slow = 0;
        workers[i].index = (int)i;
        if (pthread_create(&workers[i].id, NULL, work, &workers[i]))
            abort();
    }
    pthread_barrier_wait(&gate);
    getrusage(RUSAGE_SELF, &before);
    t0 = now();
    sleep(seconds);
    atomic_store(&stop, 1);
    for (i = 0; i < THREADS; i++)
        pthread_join(workers[i].id, NULL);
    dt = now() - t0;
    getrusage(RUSAGE_SELF, &after);
    for (i = 0; i < THREADS; i++) {
        struct worker *w = &workers[i];
        unsigned long kept = w->slow < SAMPLES ? w->slow : SAMPLES;

        total += w->n; slow += w->slow;
        least = w->n < least ? w->n : least;
        most = w->n > most ? w->n : most;
        memcpy(all + n, w->ns, kept * sizeof(*all));
        n += kept;
    }
    for (i = 0; i < 8; i++)
        ok &= guarded[i] == total;
    ok &= least != 0;
    qsort(all, n, sizeof(*all), by_value);
    for (i = 0; i < n; i++)
        sum += all[i];
    waited_ms = (unsigned long)(sum / 1000000u);
    cpu_ms = (unsigned long)((after.ru_utime.tv_sec - before.ru_utime.tv_sec + after.ru_stime.tv_sec - before.ru_stime.tv_sec) * 1000 +
                             (after.ru_utime.tv_usec - before.ru_utime.tv_usec + after.ru_stime.tv_usec - before.ru_stime.tv_usec) / 1000);
    printf("{\"fixture\":\"lock_bench\",\"event\":\"phase\",\"name\":\"%s\",\"ok\":%s,\"locks_per_s\":%lu,\"contended\":%lu,\"wait_avg_ns\":%lu,\"wait_p50_ns\":%u,\"wait_p99_ns\":%u,"
           "\"wait_max_ns\":%u,\"over_100us\":%lu,\"waited_ms\":%lu,\"cpu_ms\":%lu,\"least\":%lu,\"most\":%lu,\"weak\":%lu}\n",
           name, ok ? "true" : "false", (unsigned long)(total * 1000000000ull / dt), slow, n ? (unsigned long)(sum / n) : 0, n ? all[n / 2] : 0, n ? all[n * 99 / 100] : 0,
           n ? all[n - 1] : 0, (unsigned long)({ size_t k = n; while (k && all[k - 1] > 100000) k--; n - k; }), waited_ms, cpu_ms, least, most, workers[0].n);
    fflush(stdout);
    if (!ok)
        exit(1);
}

/* Two threads take turns through one word: every wait has exactly one wake, so a lost one stops the run. */
static _Atomic int turn;
static void *ping(void *arg)
{
    int me = (int)(intptr_t)arg, i;

    for (i = 0; i < 200000; i++) {
        while (atomic_load(&turn) != me)
            syscall(SYS_futex, &turn, FUTEX_WAIT_PRIVATE, !me, NULL, NULL, 0);
        if (i % 1000 == 0)
            busy(30000);                        /* sometimes longer than the spin: the other one sleeps */
        atomic_store(&turn, !me);
        syscall(SYS_futex, &turn, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
    }
    return NULL;
}

int main(void)
{
    pthread_mutexattr_t a;
    pthread_t p[2];
    uint64_t t;
    int i;

    for (i = 0; i < THREADS; i++)
        if (!(workers[i].ns = malloc(SAMPLES * sizeof(uint32_t))))
            abort();
    pthread_mutexattr_init(&a);
    pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&pi_mutex, &a);
    phase("mutex-1us", 0, 1000, 0, 0, 5);
    between_ns = 12000;
    phase("mutex-game", 0, 1000, 0, 0, 5);              /* ten threads that work between their turns: the lock is wanted most of the time, not always */
    between_ns = 2000;
    phase("word-1us", 1, 1000, 0, 0, 5);
    phase("pi-1us", 2, 1000, 0, 0, 5);
    phase("mutex-weak-thread", 0, 1000, 0, 1, 5);       /* one thread of the lowest priority must get its turns */
    phase("mutex-holder-sleeps", 0, 0, 2000, 0, 5);
    phase("word-holder-sleeps", 1, 0, 2000, 0, 5);
    alarm(120);
    t = now();
    for (i = 0; i < 2; i++)
        pthread_create(&p[i], NULL, ping, (void *)(intptr_t)i);
    for (i = 0; i < 2; i++)
        pthread_join(p[i], NULL);
    printf("{\"fixture\":\"lock_bench\",\"event\":\"done\",\"ok\":true,\"turn_ns\":%lu}\n", (unsigned long)((now() - t) / 400000));
    return 0;
}
