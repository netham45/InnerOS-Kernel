/*
 * futex_wake_stress_host.c - real-hardware stress of the lease-free private FUTEX_WAKE ordering (docs/PS5_FUTEX_WAKE_FAST.md; the exhaustive
 * model is tests/futex_wake_tso_model.py).  Two threads, many rounds:
 *   waker : word = 1;            FENCE; hit = (cnt == 0)            (the core's fast path)
 *   waiter: cnt = 1;             FENCE; sleeps = (word == 0)        (futex_hb_waiters_inc, then futex_get_value_locked)
 * A round where the waker HITS and the waiter SLEEPS is a lost wakeup and must never occur.  Build with -DNO_WAKER_FENCE / -DNO_WAITER_FENCE
 * to see that the stress can observe the store->load reordering at all (the harness requires at least one violation then).
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef ROUNDS
#define ROUNDS 1000000
#endif

static volatile int word, cnt;
static int hit, sleeps;
static pthread_barrier_t bar_start, bar_end;
static long violations;

#ifdef NO_WAKER_FENCE
#define WAKER_FENCE() __asm__ volatile("" ::: "memory")
#else
#define WAKER_FENCE() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#endif
#ifdef NO_WAITER_FENCE
#define WAITER_FENCE() __asm__ volatile("" ::: "memory")
#else
#define WAITER_FENCE() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#endif

static void *waker(void *p)
{
    (void)p;
    for (long i = 0; i < ROUNDS; i++) {
        pthread_barrier_wait(&bar_start);
        word = 1;
        WAKER_FENCE();
        hit = (cnt == 0);
        pthread_barrier_wait(&bar_end);
    }
    return NULL;
}

static void *waiter(void *p)
{
    (void)p;
    for (long i = 0; i < ROUNDS; i++) {
        pthread_barrier_wait(&bar_start);
        cnt = 1;
        WAITER_FENCE();
        sleeps = (word == 0);
        pthread_barrier_wait(&bar_end);
    }
    return NULL;
}

int main(void)
{
    pthread_t a, b;

    pthread_barrier_init(&bar_start, NULL, 3);
    pthread_barrier_init(&bar_end, NULL, 3);
    pthread_create(&a, NULL, waker, NULL);
    pthread_create(&b, NULL, waiter, NULL);
    for (long i = 0; i < ROUNDS; i++) {
        word = 0; cnt = 0; hit = sleeps = 0;
        pthread_barrier_wait(&bar_start);
        pthread_barrier_wait(&bar_end);
        if (hit && sleeps)
            violations++;
    }
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    printf("rounds=%d violations=%ld\n", ROUNDS, violations);
    return 0;
}
