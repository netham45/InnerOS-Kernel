/* Host test of core/target/ps5/ps5_lease_stats.c: the `ps5: lease:` ring lines come out only while RUNNING, carry the kernel's counters in the documented order, and are skipped (nothing read) otherwise. */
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

struct lkl_keep lkl_keep;
static char ring[16384];
static unsigned long long big = 1;          /* counter scale: 1 = readable values, 10^9 = a long uptime (12-digit event counts, 15-digit cycle counts) for the line length check */
static int records, longest, partial;
static int calls_acct, calls_fault, calls_irq;
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    char rec[1024];
    size_t l;

    va_start(ap, fmt);
    vsnprintf(rec, sizeof(rec), fmt, ap);
    va_end(ap);
    l = strlen(rec);
    records++;
    if (l == 0 || rec[l - 1] != '\n')
        partial++;                                           /* a fragment would be a record of its own in the ring */
    else if ((int)l - 1 > longest)
        longest = (int)l - 1;
    strncat(ring, rec, sizeof(ring) - strlen(ring) - 1);
    return 0;
}
int lkl_ext_user_cpu_acct_snapshot(struct k_cpu_acct *o)
{
    unsigned i;
    calls_acct++;
    o->version = 1; o->gets = 1000 * big; o->waits = 200 * big; o->wait_tsc = 3000 * big; o->max_waiters = 9;
    for (i = 0; i < LKL_SNAP_ACCT_HOLD_KINDS; i++) { o->holds[i] = (10 + i) * big; o->held_tsc[i] = (100 + i) * big * (big > 1 ? 1000 : 1); }
    for (i = 0; i < LKL_SNAP_ACCT_WAIT_BUCKETS; i++) o->waiters_hist[i] = (500 + i) * big;
    o->exec_replace_count = 1; o->exec_replace_tsc = 2; o->exec_image_count = 3; o->exec_image_tsc = 4; o->exit_count = 5; o->exit_tsc = 6; o->mm_teardown_count = 7; o->mm_teardown_tsc = 8;
    return 0;
}
int lkl_ext_user_fault_profile_snapshot(struct k_fault_profile_ext *o)
{
    calls_fault++;
    o->base.calls = 77 * big; o->base.wait_cycles = 11 * big; o->base.lease_cycles = 22 * big; o->base.mm_fault_cycles = 33 * big; o->base.project_calls = 44 * big; o->base.project_cycles = 55 * big;
    o->base.max_lease_cycles = 66 * big; o->base.retries = 5 * big; o->base.major_calls = 6 * big; o->base.major_cycles = 7 * big;
    return 0;
}
int lkl_cpu_acct_irqs_snapshot(struct k_irq_timer *o)
{
    calls_irq++;
    o->version = 1; o->irq_count[3] = 4; o->irq_count[9] = 5; o->irq_tsc[3] = 40; o->irq_tsc[9] = 50; o->sirq_count[1] = 6; o->sirq_tsc[1] = 60; o->irq_exit_count = 7; o->irq_exit_tsc = 70; o->defer_max = 1599000ull * 925 * big; o->irq_exit_max = 1599000ull * 12; o->irq_max[5] = 1599000ull * 40; o->irq_max[9] = 1599000ull * 70; o->sirq_max[1] = 1599000ull * 3; o->defer_count = 8; o->defer_tsc = 80;
    return 0;
}
int lkl_cpu_acct_holdhist_snapshot(struct k_holdhist *o)
{
    o->count[0][22] = 1 * big; o->count[1][22] = 2 * big; o->count[2][41] = 7 * big; o->count[5][32] = 4 * big; o->max_tsc = 123456789 * big; o->max_kind = 2; o->max_key = 9; o->max_switches = 3 * big;
    {   unsigned b; for (b = 23; b < 41; b++) o->count[3][b] = 123456789ull * (big > 1 ? 10 : 1); }
    return 0;
}
static int calls_lh;
int lkl_cpu_acct_longholds_snapshot(struct k_longholds *o)
{
    unsigned i;

    calls_lh++;
    o->version = 1; o->long_count = 40 * big; o->long_tsc = 1599000ull * 900 * big; o->all_count = 1000000 * big; o->all_tsc = 1599000ull * 90000 * big;
    o->agg[5].tsc = 1599000ull * 500 * big; o->agg[5].key = 202; o->agg[5].holds = 7 * big; strcpy(o->agg[5].comm, "Isolated Web Co");
    o->agg[9].tsc = 1599000ull * 800 * big; o->agg[9].key = 512; o->agg[9].holds = 9; strcpy(o->agg[9].comm, "plasmashell");
    o->agg[20].tsc = 1599000ull * 100 * big; o->agg[20].key = 9; o->agg[20].holds = 1; strcpy(o->agg[20].comm, "kswapd0");
    o->agg[21].tsc = 1599000ull * 50 * big; o->agg[21].key = 3; o->agg[21].holds = 1; strcpy(o->agg[21].comm, "dropped4th");
    o->hold[3].tsc = 1599000ull * 1500 * big; o->hold[3].kind = 1; o->hold[3].switches = 4; o->hold[3].nslices = 12; o->hold[3].dropped = 2; o->hold[3].end_tsc = 1599000000ull * 7000;
    for (i = 0; i < 12; i++) { o->hold[3].ent[i].tsc = 1599000ull * (i + 1) * 10 * big; o->hold[3].ent[i].key = 100 + i; o->hold[3].ent[i].slices = i + 1; strcpy(o->hold[3].ent[i].comm, i == 11 ? "Isolated Web Co" : "Web Content"); }
    o->hold[7].tsc = 1599000ull * 20; o->hold[7].end_tsc = 5;
    return 0;
}
void lkl_win_stats_get(struct lkl_win_stats *o)
{
    memset(o, 0, sizeof(*o));
    o->slots_live = 123; o->bytes_live = (lkl_u64)512 << 20; o->imported = 5000 * big; o->released = 4877 * big; o->refused = 2; o->unmap_stuck = 1; o->objs_live = 40; o->objs_created = 900 * big; o->obj_chunks = 8000 * big;
}
void ps5_ad_shmmap_stats(struct ps5_shmmap_stats *o)
{
    memset(o, 0, sizeof(*o));
    o->live = 4001; o->maps = 70000 * (unsigned)(big > 1 ? 1 : 1); o->unmaps = 65999; o->refused = 627;
}
static int calls_mm;
void lkl_mm_stats(struct lkl_mm_stats *o)
{
    calls_mm++;
    o->op_n[0] = 10; o->op_tsc[0] = 1000; o->op_max[0] = 300; o->op_n[1] = 20; o->op_tsc[1] = 2000; o->op_max[1] = 400; o->op_n[2] = 30; o->op_tsc[2] = 3000; o->op_max[2] = 500;
}
void ps5_lease_stats_line(void);

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

int main(void)
{
    lkl_keep.state = LKL_STATE_BOOTING;
    ps5_lease_stats_line();
    CHECK(ring[0] == 0 && calls_acct == 0 && calls_fault == 0 && calls_irq == 0);          /* never reads a kernel that is not running */
    lkl_keep.state = LKL_STATE_RUNNING;
    ps5_lease_stats_line();
    CHECK(calls_acct == 1 && calls_fault == 1 && calls_irq == 1);
    CHECK(strstr(ring, "ps5: lease: tsc=") != NULL);
    CHECK(strstr(ring, "gets=1000 waits=200 wait=3000 maxw=9\n"));
    CHECK(strstr(ring, "ps5: lease: held n/cyc sys=10/100 fault=11/101 ext=12/102\n"));
    CHECK(strstr(ring, "ps5: lease: held2 n/cyc irq=13/103 kth=14/104 idle=15/105\n"));
    CHECK(strstr(ring, "waiters 0=500 1=501 2=502 3-4=503 5-8=504 9-16=505 17-32=506 33+=507\n"));
    CHECK(strstr(ring, "ps5: lease: phases exec=1/2 image=3/4 exit=5/6 mmteardown=7/8\n"));
    CHECK(strstr(ring, "ps5: lease: fault calls=77 wait=11 lease=22 mmfault=33\n"));
    CHECK(strstr(ring, "ps5: lease: fault2 project=44/55 maxlease=66 retries=5 major=6/7\n"));
    CHECK(strstr(ring, "ps5: lease: irq=9/90 softirq=6/60 irq_exit=7/70 defer=8/80"));
    CHECK(strstr(ring, "ps5: lease: irqmax defer_ms=925 exit_ms=12 irq 9:70 5:40 0:0 sirq 1:3 0:0 0:0 ("));
    CHECK(strstr(ring, "ps5: lease: holdhist b22..b31 3 123456789 123456789 123456789 123456789 123456789 123456789 123456789 123456789 123456789\n"));
    CHECK(strstr(ring, "| max=123456789 kind=2 key=9 sw=3\n"));
    CHECK(strstr(ring, "ps5: lease: ops n/cyc/max map=10/1000/300 unmap=20/2000/400 prot=30/3000/500"));
    CHECK(calls_lh == 1);
    CHECK(strstr(ring, "ps5: lease: long n=40/1000000 ms=900/90000 agg plasmashell:512=800/9 Isolated_Web_Co:202=500/7 kswapd0:9=100/1\n"));   /* top three by cycles, the fourth is dropped */
    CHECK(strstr(ring, "ps5: lease: longest ms=1500 cov=780 kind=1 sw=4 sl=12/2 at=7000s Isolated_Web_Co:111=120/12 Web_Content:110=110/11 Web_Content:109=100/10\n"));
    CHECK(strstr(ring, "ps5: stats: win slots=123/16384 MiB=512 imp=5000 rel=4877 ref=2 stuck=1 objs=40/900 chunks=8000 | shm live=4001/16384 maps=70000 unmaps=65999 refused=627\n"));
    CHECK(partial == 0 && longest < 199);                  /* every line one lkl_printf, shorter than host_log's 200 byte buffer (a longer one loses its tail: the m3bm held line lost kth/idle) */
    printf("%s", getenv("DUMP") ? ring : "");
    printf("longest line %d characters, %d records\n", longest, records);
    {   /* the same lines with a long uptime's counters (16-digit cycle counts, 10^12 events) must still fit */
        big = 1000000000ull;
        records = longest = partial = 0;
        ring[0] = 0;
        lkl_keep.state = LKL_STATE_RUNNING;
        ps5_lease_stats_line();
        CHECK(partial == 0 && longest < 199 && records > 10);
        printf("worst-case longest line %d characters, %d records\n", longest, records);
    }
    lkl_keep.state = LKL_STATE_DEAD;
    ring[0] = 0;
    ps5_lease_stats_line();
    CHECK(ring[0] == 0 && calls_acct == 2);                         /* the worst-case pass above read it twice in total; a dead kernel is not read again */
    printf("ps5_lease_stats_host: %d failures\n", fails);
    return fails != 0;
}
