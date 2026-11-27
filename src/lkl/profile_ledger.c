#include "lkl_profile.h"
#define LKL_PROFILE_STDIO_IMPLEMENTATION
#include "lkl_profile_stdio.h"
#include "lkl_acct.h"
#include "lkl_config.h"
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static struct {
    int ctl_number, started, error;
    FILE *output;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int stopping;
    struct lkl_acct_buffer buffer;
    struct lkl_snap_perf previous;
    uint64_t window, previous_ns;
} ledger = { .lock = PTHREAD_MUTEX_INITIALIZER,
    .changed = PTHREAD_COND_INITIALIZER };
static atomic_bool recording;
static _Atomic uint64_t phase_ns[LKL_P_COUNT], phase_count[LKL_P_COUNT];

uint64_t
lkl_profile_now(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + now.tv_nsec;
}

int
lkl_profile_enabled(void)
{
    const char *value = lkl_config_get("LKL_PROFILE_LEDGER");
    return value != NULL && strcmp(value, "1") == 0;
}

struct lkl_profile_scope
lkl_profile_push(enum lkl_profile_phase phase, int held)
{
    (void)held; /* A userspace collector never owns the Linux CPU lease. */
    return (struct lkl_profile_scope){
        atomic_load_explicit(&recording, memory_order_relaxed) ? lkl_profile_now() : 0,
        phase
    };
}

void
lkl_profile_pop(struct lkl_profile_scope *scope)
{
    if (scope->started != 0 && scope->phase < LKL_P_COUNT) {
        uint64_t now = lkl_profile_now();
        if (now >= scope->started) {
            atomic_fetch_add_explicit(&phase_ns[scope->phase], now - scope->started, memory_order_relaxed);
            atomic_fetch_add_explicit(&phase_count[scope->phase], 1, memory_order_relaxed);
        }
    }
    scope->started = 0;
}

static int
read_perf(struct lkl_snap_perf *perf)
{
    struct lkl_ctl_snapshot_args a;
    int error = lkl_acct_read(ledger.ctl_number, LKL_SNAP_PERF, &ledger.buffer, &a);
    if (error != 0)
        return error;
    if (a.out_len < sizeof(*perf))
        return EPROTO;
    memcpy(perf, a.buf, sizeof(*perf));
    if (perf->size < sizeof(*perf) || perf->size > a.out_len ||
        perf->version != LKL_SNAP_PERF_VERSION)
        return EPROTO;
    return (perf->flags & LKL_PERF_F_ON) != 0 ? 0 : ENOTSUP;
}

static int
emit_window_body(void)
{
    struct lkl_snap_perf perf;
    int error = read_perf(&perf);
    if (error != 0)
        return error;
    uint64_t now = lkl_profile_now();
    if (now == 0 || now < ledger.previous_ns)
        return EIO;
    /* Snapshot endpoints carry Linux pid/tid and native pid/tid directly.
     * No sampled endpoint CPU-time attribution is inferred from wall time. */
    error = lkl_acct_dump(ledger.ctl_number, ledger.output, &ledger.buffer);
    if (error != 0)
        return error;
    unsigned incomplete = 0;
    for (unsigned i = 0; i < 3; i++)
        if (perf.entries[i] < ledger.previous.entries[i]) incomplete = 1;
    for (unsigned i = 0; i < LKL_PERF_PHASES; i++)
        if (perf.phase_sum[i] < ledger.previous.phase_sum[i]) incomplete = 1;
    if (lkl_profile_record_printf(ledger.output,
        "{\"event\":\"profile_window\",\"endpoint\":\"core\",\"window\":%" PRIu64
        ",\"start_ns\":%" PRIu64 ",\"end_ns\":%" PRIu64 ",\"incomplete\":%s}\n",
        ++ledger.window, ledger.previous_ns, now, incomplete ? "true" : "false") < 0)
        return errno;
    if (!incomplete) {
        for (unsigned i = 0; i < LKL_PERF_PHASES; i++) {
            if (lkl_profile_record_printf(ledger.output,
                "{\"event\":\"profile_phase\",\"endpoint\":\"core\",\"window\":%" PRIu64
                ",\"phase\":%u,\"cycles\":%llu}\n", ledger.window, i,
                perf.phase_sum[i] - ledger.previous.phase_sum[i]) < 0)
                return errno;
        }
    }
    for (unsigned i = 0; i < LKL_P_COUNT; i++) {
        if (atomic_load_explicit(&phase_count[i], memory_order_relaxed) == 0)
            continue;
        if (lkl_profile_record_printf(ledger.output,
            "{\"event\":\"profile_controller\",\"window\":%" PRIu64
            ",\"phase\":%u,\"ns\":%" PRIu64 ",\"count\":%" PRIu64 "}\n",
            ledger.window, i,
            atomic_load_explicit(&phase_ns[i], memory_order_relaxed),
            atomic_load_explicit(&phase_count[i], memory_order_relaxed)) < 0)
            return errno;
    }
    struct lkl_profile_stdio_stats stats;
    lkl_profile_stdio_snapshot(&stats);
    if (lkl_profile_record_printf(ledger.output,
        "{\"event\":\"profile_stdio\",\"window\":%" PRIu64
        ",\"calls\":%" PRIu64 ",\"bytes\":%" PRIu64 ",\"errors\":%" PRIu64
        ",\"elapsed_ns\":%" PRIu64 ",\"flush_calls\":%" PRIu64
        ",\"flush_ns\":%" PRIu64 ",\"unknown_bytes_calls\":%" PRIu64 "}\n",
        ledger.window, stats.calls, stats.bytes, stats.errors, stats.elapsed_ns,
        stats.flush_calls, stats.flush_ns, stats.unknown_bytes_calls) < 0)
        return errno;
    ledger.previous = perf;
    ledger.previous_ns = now;
    return 0;
}

static int
emit_window(void)
{
    struct lkl_profile_scope scope = lkl_profile_push(LKL_P_PROFILE, 0);
    int error = emit_window_body();
    lkl_profile_pop(&scope);
    return error;
}

static void *
sample_thread(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&ledger.lock);
    while (!ledger.stopping) {
        struct timespec deadline;
        if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
            ledger.error = errno;
            break;
        }
        deadline.tv_sec++;
        int error = 0;
        while (!ledger.stopping && error == 0)
            error = pthread_cond_timedwait(&ledger.changed, &ledger.lock, &deadline);
        if (error != 0 && error != ETIMEDOUT) {
            ledger.error = error;
            break;
        }
        if (ledger.stopping)
            break;
        pthread_mutex_unlock(&ledger.lock);
        error = emit_window();
        pthread_mutex_lock(&ledger.lock);
        if (error != 0) {
            ledger.error = error;
            break;
        }
    }
    pthread_mutex_unlock(&ledger.lock);
    if (ledger.error == 0)
        ledger.error = emit_window();
    return NULL;
}

int
lkl_profile_start(int ctl_number, FILE *trace)
{
    if (ledger.started || trace == NULL)
        return EINVAL;
    if (!lkl_profile_enabled())
        return 0;
    ledger.ctl_number = ctl_number;
    ledger.output = trace;
    ledger.stopping = ledger.error = 0;
    ledger.window = 0;
    ledger.previous_ns = lkl_profile_now();
    int error = read_perf(&ledger.previous);
    if (error != 0) {
        lkl_acct_release(&ledger.buffer);
        return error;
    }
    lkl_profile_stdio_select(trace);
    atomic_store_explicit(&recording, 1, memory_order_relaxed);
    error = pthread_create(&ledger.thread, NULL, sample_thread, NULL);
    if (error != 0) {
        atomic_store_explicit(&recording, 0, memory_order_relaxed);
        lkl_profile_stdio_select(NULL);
        lkl_acct_release(&ledger.buffer);
        return error;
    }
    ledger.started = 1;
    return 0;
}

int
lkl_profile_stop(void)
{
    if (!ledger.started)
        return 0;
    pthread_mutex_lock(&ledger.lock);
    ledger.stopping = 1;
    pthread_cond_signal(&ledger.changed);
    pthread_mutex_unlock(&ledger.lock);
    int error = pthread_join(ledger.thread, NULL);
    if (error != 0)
        return error;
    /* The thread always emits a final window, including an immediate stop. */
    error = ledger.error;
    atomic_store_explicit(&recording, 0, memory_order_relaxed);
    lkl_profile_stdio_select(NULL);
    lkl_acct_release(&ledger.buffer);
    ledger.started = 0;
    return error;
}
