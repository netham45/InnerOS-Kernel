#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/* Test blobs block a slowthrd* NEW_THREAD start in an unposted DEAD-aware
 * host semaphore wait. HALT must unwind the entry frame, drain siblings,
 * allow RESET and permit unload; production blobs contain no hook.
 * usage: slowthrd [NTHREADS] [ROUNDS] [ROUND_MS] */
static void *worker(void *arg)
{
    (void)arg;
    for (;;) pause();
    return NULL;
}

int main(int argc, char **argv)
{
    int nthreads = argc > 1 ? atoi(argv[1]) : 6, rounds = argc > 2 ? atoi(argv[2]) : 1000, round_ms = argc > 3 ? atoi(argv[3]) : 50, r, i;
    long created = 0, failed = 0;
    struct timespec ts;

    if (nthreads > 64) nthreads = 64;
    for (r = 0; r < rounds; r++) {
        for (i = 0; i < nthreads; i++) {
            pthread_t t;

            if (pthread_create(&t, NULL, worker, NULL) == 0) { created++; pthread_detach(t); } else failed++;
        }
        ts.tv_sec = round_ms / 1000; ts.tv_nsec = (long)(round_ms % 1000) * 1000000L;
        nanosleep(&ts, NULL);
    }
    printf("{\"fixture\":\"slowthrd\",\"threads\":%ld,\"failed\":%ld,\"rounds\":%d}\n", created, failed, rounds);
    return 0;
}
