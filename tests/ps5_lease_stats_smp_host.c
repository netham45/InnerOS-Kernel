/* Host test of the per-CPU lease lines of core/target/ps5/ps5_lease_stats.c (LKL_SMP build) with a stubbed lease peek: a failing peek prints `peek_fail` and nothing
 * else for that CPU (no `lease2` line built from an uninitialised or half-written struct), a good peek prints the lease/lease2 lines, and the L1 fields ride along. */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include "lkl_keep.h"
#include "snap_kernel_internal.h"
#include "lkl_mm.h"
#include "lease_internal.h"
#include "ps5_kmirror.h"
#include "window.h"
#include "ps5_ad_shmmap.h"
#include <uapi/asm/lkl_control_acct.h>

struct lkl_keep lkl_keep;
struct lkl_blob_header lkl_blob_header;
static char ring[65536];
static int longest;
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    char rec[1024];
    size_t l;

    va_start(ap, fmt);
    vsnprintf(rec, sizeof(rec), fmt, ap);
    va_end(ap);
    l = strlen(rec);
    if ((int)l - 1 > longest)
        longest = (int)l - 1;
    strncat(ring, rec, sizeof(ring) - strlen(ring) - 1);
    return 0;
}
int lkl_ext_user_cpu_acct_snapshot(struct k_cpu_acct *o) { memset(o, 0, sizeof(*o)); o->version = 1; return 0; }
int lkl_ext_user_fault_profile_snapshot(struct k_fault_profile_ext *o) { memset(o, 0, sizeof(*o)); return 0; }
int lkl_cpu_acct_irqs_snapshot(struct k_irq_timer *o) { memset(o, 0, sizeof(*o)); o->version = 1; return 0; }
int lkl_cpu_acct_holdhist_snapshot(struct k_holdhist *o) { memset(o, 0, sizeof(*o)); return 0; }
int lkl_cpu_acct_longholds_snapshot(struct k_longholds *o) { memset(o, 0, sizeof(*o)); return 0; }
void lkl_target_spin_wait_stats(unsigned long long *a, unsigned long long *b, unsigned long long *c) { *a = *b = *c = 0; }
lkl_u64 lkl_core_lease_watchdog_trips(void) { return 0; }
lkl_u64 lkl_thread_borrowed_schedule_refusals(void) { return 0; }
int lkl_thread_borrowed_schedule_site(unsigned int cpu, unsigned int recent, unsigned long *site, lkl_u64 *count, int *pid, unsigned long *state) { (void)cpu; (void)recent; (void)site; (void)count; (void)pid; (void)state; return 0; }
unsigned long long lkl_target_spin_wait_cycles(void) { return 0; }
void lkl_cpu_wait_kind_snapshot(lkl_u64 n[2], lkl_u64 tsc[2]) { n[0] = n[1] = tsc[0] = tsc[1] = 0; }
int lkl_cpu_get(void) { return 0; }
unsigned lkl_host_control_acct_snapshot(lkl_u64 totals[5], lkl_u64 (*sites)[LKL_CONTROL_ACCT_SITE_COLS], unsigned max) { (void)sites; (void)max; memset(totals, 0, 5 * sizeof(lkl_u64)); return 0; }
void lkl_sched_load_snapshot(lkl_s64 *r, lkl_s64 *u, lkl_u64 *p) { *r = *u = 0; *p = 0; }
int lkl_host_thread_runstate(void *td) { (void)td; return 4; }
lkl_u64 lkl_host_irq_pending(void) { return 3; }
unsigned int lkl_ncpus(void) { return 3; }
int lkl_cpu_token_acct_snapshot(unsigned int cpu, struct lkl_snap_lease_cpu_acct *o) { (void)cpu; memset(o, 0, sizeof(*o)); return 0; }
int lkl_lease_free_watch_get(unsigned int cpu, lkl_u64 *cur, lkl_u64 *max, lkl_u64 *rep, lkl_u64 *irq)
{
    *cur = 7 + cpu; *max = 70; *rep = 2; *irq = 11;
    return 0;
}
int lkl_cpu_lease_peek_cpu(int cpu, struct k_peek *p)
{
    if (cpu == 1) {                 /* fails after scribbling an owner: the old code printed lease2 from this */
        memset(p, 0, sizeof(*p));
        p->owner = 0xdead;
        p->cur_pid = 99;
        return -1;
    }
    memset(p, 0, sizeof(*p));
    if (cpu == 0) {
        p->owner = 0xabc; p->held_ms = 5; p->cur_pid = 42; p->irq_pend_ms = 13; p->irq_events = 0x10; p->irq_carrier = 0x20;
        strcpy(p->cur_comm, "worker");
    }
    return 0;
}
void ps5_lease_stats_line(void);

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

int main(void)
{
    lkl_keep.state = LKL_STATE_RUNNING;
    ps5_lease_stats_line();
    CHECK(strstr(ring, "ps5: lease: cpu=1 peek_fail\n") != NULL);
    CHECK(strstr(ring, "ps5: lease2: cpu=1 ") == NULL);
    CHECK(strstr(ring, "ps5: lease: cpu=1 owner=") == NULL);
    CHECK(strstr(ring, "ps5: lease: cpu=0 owner=abc st=4 held_ms=5 pid=42 ") != NULL);
    CHECK(strstr(ring, "ps5: lease2: cpu=0 pid=42 ") != NULL && strstr(ring, "comm=worker\n") != NULL);
    CHECK(strstr(ring, "ps5: lease: cpu=2 owner=0 ") != NULL && strstr(ring, "ps5: lease2: cpu=2 ") == NULL);       /* a free token has no holder line */
    CHECK(strstr(ring, "ps5: lease: cpu=0 irq_pend_ms=13 irq_events=10 irq_carrier=20 irq_pend_max_ms=11 free_sleepers_ms=7 free_sleepers_max_ms=70 free_reports=2 host_irq_pending=3\n") != NULL);
    CHECK(longest < 199);
    printf("%sps5_lease_stats_smp_host: %d failures\n", getenv("DUMP") ? ring : "", fails);
    return fails != 0;
}
