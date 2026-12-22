/* Focused host exercise of the real PF/SMP lease diagnostic. */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "../core/entry/lease.c"

static lkl_u64 now_ns, passes;
static int native_state = 4, snapshot_busy, request_busy, pending_request;
static unsigned requests, cancellations;
static struct k_lease_stack_ring sample_ring;
static char output[16384];
static size_t output_len;
static unsigned checks;

#define CHECK(x) do { checks++; if (!(x)) { fprintf(stderr, "check failed: %s:%d: %s\n%s", __FILE__, __LINE__, #x, output); exit(1); } } while (0)

struct lkl_host_operations lkl_core_host_ops;
char __core_text_start[128], __core_code_end[1];

static lkl_u64 test_time(void) { return now_ns; }
int lkl_printf(const char *fmt, ...)
{
    int n;
    va_list ap;

    va_start(ap, fmt);
    n = vsnprintf(output + output_len, sizeof(output) - output_len, fmt, ap);
    va_end(ap);
    if (n > 0 && (size_t)n < sizeof(output) - output_len)
        output_len += (size_t)n;
    return n;
}
ps5_u64 ps5_fw(enum ps5_fw_id id)
{
    switch (id) {
    case PS5_FW_HELPERS_THREAD_RUNNING_STATE: return 4;
    case PS5_FW_PS5_CONST_RUNSTATE_INHIB: return 1;
    case PS5_FW_PS5_CONST_RUNSTATE_CAN_RUN: return 2;
    case PS5_FW_PS5_CONST_RUNSTATE_RUNQ: return 3;
    default: return 0;
    }
}
lkl_u64 lkl_cpu_carrier_passes(unsigned int cpu) { (void)cpu; return passes; }
int lkl_host_thread_runstate(void *td) { (void)td; return native_state; }
static int probe_gone;
static unsigned running_n = 2, running_calls;
static unsigned wait_reports;
static lkl_u64 wait_report_owner;
void lkl_target_lease_wait_report(unsigned cpu, lkl_u64 owner)
{
    (void)cpu;
    wait_reports++;
    wait_report_owner = owner;
}
int lkl_host_thread_probe(void *td, struct lkl_host_td_probe *o)
{
    (void)td;
    if (probe_gone)
        return -1;
    memset(o, 0, sizeof(*o));
    o->state = 3; o->oncpu = 255; o->tid = 4242; o->sel = 7; o->pri = 746; o->base = 746; o->cls = 2; o->user = 746;
    strcpy(o->name, "ownerthread");
    return 0;
}
unsigned lkl_host_threads_running(struct lkl_host_td_probe *out, unsigned max)
{
    unsigned i;

    running_calls++;
    for (i = 0; i < running_n && i < max; i++) {
        memset(&out[i], 0, sizeof(out[i]));
        out[i].state = 4; out[i].oncpu = (lkl_s32)(7 + i); out[i].tid = 100 + (lkl_s32)i; out[i].sel = 7; out[i].pri = 719; out[i].base = 719; out[i].cls = 2; out[i].user = 719;
        strcpy(out[i].name, i ? "second" : "gameoverlayui");
    }
    return running_n;
}
void lkl_cpu_sample_configure(unsigned long lo, unsigned long hi) { (void)lo; (void)hi; }
_Bool lkl_cpu_sample_request_cpu(unsigned int cpu, unsigned long owner)
{
    (void)cpu; (void)owner;
    if (request_busy || pending_request)
        return 0;
    pending_request = 1;
    requests++;
    return 1;
}
void lkl_cpu_sample_missed_cpu(unsigned int cpu)
{
    (void)cpu;
    cancellations++;
    pending_request = 0;
}
int lkl_cpu_samples_snapshot_cpu(unsigned int cpu, lkl_u64 seen,
                                  struct k_lease_stack_ring *out)
{
    (void)cpu;
    if (snapshot_busy || pending_request)
        return -11;
    out->wr = sample_ring.wr;
    if (sample_ring.wr > seen)
        out->ring[(sample_ring.wr - 1) % LEASE_STACK_RING] =
            sample_ring.ring[(sample_ring.wr - 1) % LEASE_STACK_RING];
    return 0;
}

static unsigned occurrences(const char *needle)
{
    unsigned n = 0;
    const char *at = output;

    while ((at = strstr(at, needle)) != NULL) {
        n++;
        at += strlen(needle);
    }
    return n;
}
static struct k_peek holder(lkl_u64 owner, lkl_u64 age)
{
    struct k_peek p = { .owner = owner, .held_ms = age, .cur_pid = 37 };

    memcpy(p.cur_comm, "idle_host/3", 12);
    return p;
}
static void reset(void)
{
    memset(lease_diag, 0, sizeof(lease_diag));
    memset(&sample_ring, 0, sizeof(sample_ring));
    memset(output, 0, sizeof(output));
    output_len = 0;
    now_ns = 1000000000ull;
    passes = 5;
    native_state = 4;
    snapshot_busy = request_busy = pending_request = 0;
    requests = cancellations = 0;
    wait_reports = 0;
    wait_report_owner = 0;
}
static void sample(struct k_peek p, lkl_u64 delta_ns)
{
    now_ns += delta_ns;
    lease_diag_sample(3, &p);
}
int main(void)
{
    struct k_peek p;

    lkl_core_host_ops.time = test_time;
    reset();
    sample(holder(0x55, 100), 0);
    sample(holder(0x55, 240), 10000000);
    CHECK(output_len == 0);
    passes = 12;
    snapshot_busy = 1; /* a profiler request transiently owns the sample slot */
    sample(holder(0x55, 300), 10000000);
    CHECK(occurrences("ps5: lease-long cpu=") == 1);
    CHECK(strstr(output, "held_ms=300 pass=7 st=4") != NULL);
    CHECK(strstr(output, "on_ms=20 desched_ms=0 blocked_ms=0") != NULL);
    CHECK(occurrences("lease-long-stack") == 0);
    CHECK(wait_reports == 0);                               /* a running owner has no wait to name */
    /* The scheduler view: the owner's fields and the running threads (once per 2 s). */
    CHECK(occurrences("ps5: lease-long-sched cpu=3 owner=55 st=3 oncpu=255 sel=7 pri=746 base=746 cls=2 user=746 htid=4242 ownerthread\n") == 1);
    CHECK(occurrences("ps5: lease-long-running n=2 shown=2\n") == 1);
    CHECK(strstr(output, "ps5: lease-long-running htid=100 oncpu=7 sel=7 pri=719 base=719 cls=2 user=719 gameoverlayui\n") != NULL);
    CHECK(strstr(output, "ps5: lease-long-running htid=101 oncpu=8 sel=7 pri=719 base=719 cls=2 user=719 second\n") != NULL);
    CHECK(running_calls == 1);
    snapshot_busy = 0;
    sample(holder(0x55, 310), 10000000);
    CHECK(requests == 1 && cancellations == 0);
    pending_request = 0; /* holder polled and published its guest stack */
    sample_ring.ring[0].n = 2;
    sample_ring.ring[0].pc[0] = (lkl_u64)(unsigned long)__core_text_start + 16;
    sample_ring.ring[0].pc[1] = (lkl_u64)(unsigned long)__core_text_start + 32;
    sample_ring.wr = 1;
    sample(holder(0x55, 320), 10000000);
    CHECK(occurrences("lease-long-stack") == 1);
    CHECK(strstr(output, "pcs=10,20,0,0,0") != NULL);
    sample(holder(0x55, 350), 10000000);
    CHECK(occurrences("ps5: lease-long cpu=") == 1);
    sample(holder(0x55, 1300), 1000000000);
    CHECK(occurrences("ps5: lease-long cpu=") == 2);
    CHECK(occurrences("lease-long-sched") == 2 && running_calls == 1);     /* the owner line follows every report; the running walk is rate limited to once per 2 s */
    CHECK(occurrences("lease-long-stack") == 1);
    p = holder(0, 0);
    sample(p, 10000000);
    CHECK(occurrences("unavailable") == 0);

    reset();
    native_state = 3; /* firmware RUNQ */
    sample(holder(0x66, 100), 0);
    sample(holder(0x66, 4900), 10000000);
    CHECK(strstr(output, "desched_ms=10 blocked_ms=0") != NULL);
    CHECK(requests == 1 && occurrences("lease-long-stack") == 0);
    pending_request = 0; /* owner resumes and samples its own stack */
    sample_ring.ring[0].n = 2;
    sample_ring.ring[0].pc[0] = (lkl_u64)(unsigned long)__core_text_start + 16;
    sample_ring.ring[0].pc[1] = (lkl_u64)(unsigned long)__core_text_start + 32;
    sample_ring.wr = 1;
    sample(holder(0x66, 4910), 10000000);
    CHECK(strstr(output, "pcs=10,20,0,0,0") != NULL);

    reset();
    native_state = 1; /* firmware INHIBITED */
    sample(holder(0x77, 100), 0);
    sample(holder(0x77, 300), 10000000);
    CHECK(strstr(output, "on_ms=0 desched_ms=0 blocked_ms=10") != NULL);
    CHECK(wait_reports == 1 && wait_report_owner == 0x77); /* the blocked owner's wait is asked for with the long-hold report */

    reset();
    sample(holder(0x88, 100), 0);
    sample(holder(0x88, 300), 10000000);
    CHECK(requests == 1);
    sample(holder(0x88, 5000), 110000000);
    CHECK(occurrences("lease-long-stack") == 1);
    CHECK(strstr(output, "unavailable") != NULL);
    CHECK(cancellations == (LKL_TARGET_PROF_STACKS ? 0u : 1u));
    CHECK(occurrences("ps5: lease-long cpu=") == 1);

    reset();
    request_busy = 1; /* the legacy profiler has an outstanding request */
    sample(holder(0x99, 100), 0);
    sample(holder(0x99, 300), 10000000);
    sample(holder(0x99, 5000), 110000000);
    CHECK(requests == 0 && cancellations == 0);
    CHECK(occurrences("lease-long-stack") == 1);
    CHECK(strstr(output, "unavailable") != NULL);

    reset();
    probe_gone = 1; /* the owner thread retired before the probe pinned it */
    sample(holder(0xaa, 100), 0);
    sample(holder(0xaa, 300), 10000000);
    CHECK(strstr(output, "ps5: lease-long-sched cpu=3 owner=aa gone\n") != NULL);
    probe_gone = 0;
    printf("core_lease_pf_host: %u checks, 0 failures\n", checks);
    return 0;
}
