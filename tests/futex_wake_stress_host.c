/*
 * futex_wake_stress_host.c - real-hardware stress of the lease-free private FUTEX_WAKE ordering (docs/PS5_FUTEX_WAKE_FAST.md; the exhaustive
 * model is tests/futex_wake_tso_model.py).  Two threads, many rounds:
 *   waker : word = 1;            FENCE; hit = (cnt == 0)            (the core's fast path)
 *   waiter: atomic_inc(cnt);    FENCE; sleeps = (word == 0)        (futex_hb_waiters_inc, then futex_get_value_locked)
 * A round where the waker HITS and the waiter SLEEPS is a lost wakeup.
 * Fence mutants are informative only: in particular, the x86 locked increment already orders A.
 * Use -DRELAXED_RESERVE to model the counter update with a buffered store instead.
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef ROUNDS
#define ROUNDS 1000000
#endif

static atomic_int word, cnt;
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
        atomic_store_explicit(&word, 1, memory_order_relaxed);
        WAKER_FENCE();
        hit = atomic_load_explicit(&cnt, memory_order_relaxed) == 0;
        pthread_barrier_wait(&bar_end);
    }
    return NULL;
}

static void *waiter(void *p)
{
    (void)p;
    for (long i = 0; i < ROUNDS; i++) {
        pthread_barrier_wait(&bar_start);
#ifdef RELAXED_RESERVE
        atomic_store_explicit(&cnt, 1, memory_order_relaxed);
#else
        atomic_fetch_add_explicit(&cnt, 1, memory_order_seq_cst);
#endif
        WAITER_FENCE();
        sleeps = atomic_load_explicit(&word, memory_order_relaxed) == 0;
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
        atomic_store_explicit(&word, 0, memory_order_relaxed);
        atomic_store_explicit(&cnt, 0, memory_order_relaxed);
        hit = sleeps = 0;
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
