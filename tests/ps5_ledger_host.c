/* Host test of core/target/ps5/ps5_ledger.c (the default-off boot ledger): drives lkl_target_boot_ledger with synthetic tick times against stubbed counters and checks the window, the
 * period, the line count, the 199-character bound (even with 64-bit counters) and that nothing is emitted before/after the window. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "lkl_host.h"
#include "lkl_target.h"
#include "lkl_dev.h"
#include "lkl_net.h"
#include "lkl_vec.h"
#include "lkl_mm.h"
#include "lkl_bridge_abi.h"
#include "ps5_ptpool.h"

static char ring[1 << 20];
static unsigned ring_len, nlines, longest;
static int maxed;
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(ring + ring_len, sizeof(ring) - ring_len, fmt, ap);
    va_end(ap);
    ring_len += (unsigned)n;
    nlines++;
    if ((unsigned)n > longest)
        longest = (unsigned)n;
    return n;
}

static unsigned long long fill(void)
{
    return maxed ? ~0ull : 1000ull;
}
void lkl_dev_stats(struct lkl_dev_stats *o)
{
    memset(o, 0, sizeof(*o));
    o->blk_read_ops = o->blk_read_bytes = o->blk_write_ops = o->blk_write_bytes = o->blk_flush_ops = o->blk_errors = o->net_tx_packets = fill();
}
void lkl_net_stats(struct lkl_net_stats *o)
{
    memset(o, 0, sizeof(*o));
    o->created = o->errors = fill();
    o->sockets_live = maxed ? 0xffffffffu : 7;
}
void lkl_vec_stats_get(struct lkl_vec_stats *o)
{
    memset(o, 0, sizeof(*o));
    o->syscalls = o->page_faults = fill();
}
void lkl_mm_stats(struct lkl_mm_stats *o)
{
    memset(o, 0, sizeof(*o));
    o->attached = o->map_rw = o->map_shortage = o->errors = fill();
}
void ps5_ptpool_stats_get(struct ps5_ptpool_stats *o)
{
    o->checks = o->refused = o->walks = o->granted_pages = 0;
    o->last_free = o->min_free = maxed ? 0xffffffffu : 3000;
    o->refused = maxed ? 0xffffffffu : 0;
}
static int gpu_active;
void lkl_dev_gpu_stats(struct lkl_gpu_stats *o)
{
    memset(o, 0, sizeof(*o));
    if (gpu_active) {
        o->requests = o->resp_err = o->connects = o->ctx_created = o->blobs_created = o->blob_errors = o->io_errors = fill();
        o->sc_frames = maxed ? 0xffffffffu : 5;
    }
}

#include "../core/target/ps5/ps5_ledger.c"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main(void)
{
    unsigned long long t = 5000000000ull;       /* an arbitrary monotonic origin */
    unsigned i, before;

    /* before any call nothing exists; the first call starts the window and emits the start line + the first tick (4 lines: GPU idle) */
    CHECK(nlines == 0);
    lkl_target_boot_ledger(t);
    CHECK(strstr(ring, "ps5: ledger start period=50ms window=3000ms") != 0);
    CHECK(nlines == 1 + 3);
    CHECK(strstr(ring, "ps5: ledger +0ms blk r=1000/0K") != 0);
    CHECK(strstr(ring, "gpu rq=") == 0);        /* no GPU line while the device saw nothing */
    /* ticks every 1 ms: one emission per 50 ms only */
    before = nlines;
    for (i = 1; i < 50; i++)
        lkl_target_boot_ledger(t + i * 1000000ull);
    CHECK(nlines == before);
    gpu_active = 1;
    lkl_target_boot_ledger(t + 50000000ull);
    CHECK(nlines == before + 5);
    CHECK(strstr(ring, "ps5: ledger +50ms gpu rq=1000") != 0);
    maxed = 1;                                  /* 64-bit counters everywhere: the bound below must still hold */
    lkl_target_boot_ledger(t + 100000000ull);
    maxed = 0;
    CHECK(strstr(ring, "18446744073709551615") != 0);
    /* a tickless gap does not catch up: one emission for the next tick after a long pause */
    before = nlines;
    lkl_target_boot_ledger(t + 1000000000ull);
    lkl_target_boot_ledger(t + 1000000001ull);
    CHECK(nlines == before + 5);
    CHECK(strstr(ring, "+1000ms") != 0);
    /* the window ends once: the end line, then silence */
    lkl_target_boot_ledger(t + 3100000000ull);
    CHECK(strstr(ring, "ps5: ledger end ticks=4") != 0);
    before = nlines;
    for (i = 0; i < 100; i++)
        lkl_target_boot_ledger(t + 3200000000ull + i * 50000000ull);
    CHECK(nlines == before);
    /* every line is under 199 characters even with 64-bit counters */
    CHECK(longest < 199);
    return fails ? 1 : (printf("ps5_ledger_host: ok\n"), 0);
}
