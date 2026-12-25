/* The PS5 wake-up of threads asleep for a domain-0 page (core/entry/lease.c sampler -> core/target/ps5/ps5_hostbe.c), against a model of Sony's wait and wake rule (10.60 and 13.60):
 * an allocation succeeds while free + cached > reserve, else the thread sets the domain's flag and sleeps on the free counter's address; a page free wakes that address only when the
 * flag is set and free + cached >= the minimum.  Run by tests/core_d0wake_host.py. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "lkl_host.h"
#include "lkl_lease.h"
#include "lease_internal.h"
#include "lkl_mw.h"
#include "ps5_fw.h"
#include "ps5_hostbe.h"
#include "ps5_exit.h"
#include "ps5_hostview.h"
#include "lkl_kimports.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "check failed: %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

enum { RESERVE = 0x74 / 4, MINIMUM = 0x7c / 4, FREE = 0x80 / 4, CACHED = 0x94 / 4, WORDS = 0x88 / 2 };
#define SLEEPERS 3
#define TEXT 0x1000ull

static uint32_t counters[WORDS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static unsigned wakes, asleep, done, flag;

static void model_wakeup(const void *chan)
{
    if (chan != &counters[FREE])
        return;
    pthread_mutex_lock(&lock);
    wakes++;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&lock);
}

static void *reader(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&lock);
    while (counters[FREE] + counters[CACHED] <= counters[RESERVE]) {
        const unsigned seen = wakes;

        flag = 1;
        asleep++;
        while (wakes == seen)
            pthread_cond_wait(&cv, &lock);
        asleep--;
    }
    done++;
    pthread_mutex_unlock(&lock);
    return NULL;
}

/* Sony's page free, up to `pages` free pages: its own wake test */
static void free_up_to(uint32_t pages)
{
    int wake = 0;

    pthread_mutex_lock(&lock);
    while (counters[FREE] < pages) {
        counters[FREE]++;
        if (flag && counters[FREE] + counters[CACHED] >= counters[MINIMUM]) {
            flag = 0;
            wake = 1;
        }
    }
    pthread_mutex_unlock(&lock);
    if (wake)
        model_wakeup(&counters[FREE]);
}

static unsigned read_locked(const unsigned *p)
{
    unsigned v;

    pthread_mutex_lock(&lock);
    v = *p;
    pthread_mutex_unlock(&lock);
    return v;
}

static int reaches(const unsigned *p, unsigned want)
{
    for (int i = 0; i < 2000 && read_locked(p) != want; i++)
        usleep(1000);
    return read_locked(p) == want;
}

ps5_u64 ps5_fw_scalars[PS5_FW_COUNT];

__attribute__((constructor)) static void fw_facts(void)
{
    ps5_fw_scalars[PS5_FW_PS5_DATA_VM_COUNTERS] = (ps5_u64)(uintptr_t)counters - TEXT;
    ps5_fw_scalars[PS5_FW_PS5_OFF_VM_COUNTERS_RESERVE] = RESERVE * 4;
    ps5_fw_scalars[PS5_FW_PS5_OFF_VM_COUNTERS_FREE] = FREE * 4;
    ps5_fw_scalars[PS5_FW_PS5_OFF_VM_COUNTERS_PLUS94] = CACHED * 4;
    ps5_fw_scalars[PS5_FW_PS5_OFF_VM_COUNTERS_THRESH] = 0x9c / 4 * 4;
    ps5_fw_scalars[PS5_FW_KIMPORTS_WAKEUP] = (ps5_u64)(uintptr_t)model_wakeup - TEXT;
}

/* ---- what the sampler needs of the core: a real thread, a timed wait, idle CPUs ---- */

static struct { void (*fn)(void *); pthread_t t; } sampler_thread;
static void *trampoline(void *unused) { (void)unused; sampler_thread.fn(NULL); return NULL; }
static lkl_thread_t test_thread_create(void (*fn)(void *), void *arg)
{
    (void)arg;
    sampler_thread.fn = fn;
    return pthread_create(&sampler_thread.t, NULL, trampoline, NULL) == 0 ? 1 : 0;
}
static lkl_u64 test_time(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (lkl_u64)ts.tv_sec * 1000000000ull + (lkl_u64)ts.tv_nsec;
}
struct lkl_host_operations lkl_core_host_ops;
int lkl_mw_wait_ms(struct lkl_mw_w *w, lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms)
{
    (void)w;
    usleep(timeout_ms * 1000);
    return __atomic_load_n(word, __ATOMIC_ACQUIRE) == val ? 2 : 0;
}
void lkl_host_wake(const void *word) { (void)word; }
int lkl_host_thread_join_bounded(lkl_thread_t tid, lkl_u32 ms) { (void)tid; (void)ms; return pthread_join(sampler_thread.t, NULL); }
unsigned int lkl_ncpus(void) { return 1; }
int lkl_cpu_lease_peek_cpu(int cpu, struct k_peek *o) { (void)cpu; (void)o; return -1; }

/* reached only with a token held, a tripped watchdog or the host view; none happens here */
unsigned lkl_irq_resteer_cpu(int cpu) { (void)cpu; return 0; }
int lkl_printf(const char *fmt, ...) { (void)fmt; return 0; }
int lkl_host_thread_runstate(void *td) { (void)td; return 0; }
void lkl_core_emit_lease_trip_event(lkl_u32 threshold_ms, const struct lkl_lease_brief *lb) { (void)threshold_ms; (void)lb; abort(); }
void lkl_core_set_dead(lkl_u32 reason) { (void)reason; abort(); }
struct lkl_kimports lkl_core_imports;
void *ps5_exit_controller(void) { return NULL; }
void ps5_hostview_set_env(const struct ps5_hv_env *env) { (void)env; }

int main(void)
{
    const struct ps5_bases bases = { .text = TEXT };
    pthread_t t[SLEEPERS];

    lkl_core_host_ops.thread_create = test_thread_create;
    lkl_core_host_ops.time = test_time;
    counters[RESERVE] = 206;
    counters[MINIMUM] = 899;
    ps5_hostbe_bind(&bases);
    CHECK(lkl_core_lease_start(0) == 0);       /* BOOT with the watchdog off (the default) */

    for (int i = 0; i < SLEEPERS; i++)
        CHECK(pthread_create(&t[i], NULL, reader, NULL) == 0);
    CHECK(reaches(&asleep, SLEEPERS));

    free_up_to(270);                            /* reserve + margin: still left alone */
    usleep(100000);
    CHECK(read_locked(&wakes) == 0);

    free_up_to(540);                            /* the freeze of pf276: far above the reserve, far below the minimum */
    if (!reaches(&done, SLEEPERS)) {
        fprintf(stderr, "FAIL: %u of %d readers still asleep with %u pages free (reserve 206, minimum 899)\n", read_locked(&asleep), SLEEPERS, counters[FREE]);
        return 1;
    }
    for (int i = 0; i < SLEEPERS; i++)
        pthread_join(t[i], NULL);
    CHECK(counters[FREE] == 540 && counters[RESERVE] == 206 && counters[MINIMUM] == 899);   /* the core writes nothing in Sony's record */

    CHECK(lkl_core_lease_stop() == 0);
    puts("core_d0wake_host: PASS");
    return 0;
}
