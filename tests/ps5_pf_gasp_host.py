#!/usr/bin/env python3
"""Host test of the gasp-only core configuration: pf=gasp starts the hb / vitals / crash-detector thread with no coordinator, no printer and no bank,
and that thread writes window-less `pf core hb` lines.  The real functions are cut out of core/target/ps5/ps5_pf.c, core/entry/boot.c and
ps5/app/ps5wl_boot_core.c and run against stubs; nothing here is a re-implementation."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PF = (ROOT / 'core/target/ps5/ps5_pf.c').read_text()
BOOT = (ROOT / 'core/entry/boot.c').read_text()
RECIPE = (ROOT / 'ps5/app/ps5wl_boot_core.c').read_text()
HDR = (ROOT / 'core/include/lkl_pf.h').read_text()


def function(source, name):
    """The definition of `name`, from its return-type line(s) (`static void` / `int` on the line above, or `static int name(`) to the closing brace."""
    m = re.search(r'(?m)^(?:(?:static )?[A-Za-z_][\w ]*\n)?(?:static [\w ]+ \**)?' + re.escape(name) + r'\(', source)
    assert m, name
    start = m.start()
    opening = source.index('{', m.end())
    depth = 0
    for pos in range(opening, len(source)):
        if source[pos] == '{':
            depth += 1
        elif source[pos] == '}':
            depth -= 1
            if not depth:
                return source[start:pos + 1]
    raise AssertionError(f'unterminated {name}')


def macros(source, prefix):
    return '\n'.join(re.findall(r'(?m)^#define ' + prefix + r'\w* .*$', source))


# --- source contracts -------------------------------------------------------------------------------------------------------------------------
assert 'LKL_PF_CORE_GASP  16u' in HDR and 'PF_CORE_GASP  16u' in BOOT
assert re.search(r'names\[\] = \{"core_rec", "core_prof", "core_coord", "core_hostwait", "gasp"\}', RECIPE)
assert 'pf_core_mask & (PF_CORE_REC | PF_CORE_COORD | PF_CORE_GASP)' in BOOT       # boot starts pf for a gasp-only mask
assert BOOT.count('PF_CORE_GASP') >= 5

fixture = r'''
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define LKL_EINVAL EINVAL
#define LKL_EBUSY EBUSY
#define LKL_ENOMEM ENOMEM
#define LU(x) ((unsigned long long)(x))
#define PF_CORE_REC 1u
#define PF_CORE_PROF 2u
#define PF_CORE_COORD 4u
#define PF_CORE_HOSTWAIT 8u
#define PF_CORE_GASP 16u
#define LKL_PF_CORE_REC 1u
#define LKL_PF_CORE_PROF 2u
#define LKL_PF_CORE_COORD 4u
#define LKL_PF_CORE_HOSTWAIT 8u
#define LKL_PF_CORE_GASP 16u
#define PF_TSC_KHZ 1000ull
#define PF_PERIOD_TSC (4000ull * PF_TSC_KHZ)
#define PF_WINDOW_TSC (125ull * PF_TSC_KHZ)
#define LKL_STATE_BOOTING 1
#define LKL_STATE_RUNNING 2
''' + macros(PF, r'PF_(?:HB|VIT|CRASH)_') + r'''

typedef uint64_t lkl_u64;
typedef uint32_t lkl_u32;
typedef void *lkl_thread_t;
struct lkl_proc_pf_sample_stats { lkl_u64 ticks, pinned; lkl_u32 cursor, total, over_probe_max, laps; };
struct ps5_vitals { unsigned long long all[64]; unsigned pt_free; };
struct ps5_gauge { unsigned pt_free; };
int host_snprintf(char *buf, unsigned long size, const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}
static void ps5_vitals_snapshot(struct ps5_vitals *v) { memset(v, 0, sizeof(*v)); v->pt_free = 77; }
static int ps5_vitals_format(char *b, unsigned long l, const struct ps5_vitals *v, unsigned long long seq, unsigned long long tsc, unsigned long long dt)
{
    return host_snprintf(b, l, "\npf core vit k=%llu tsc=%llu dt=%llu pt=f%u\n", seq, tsc, dt, v->pt_free);
}
static void ps5_gauge_from_vitals(struct ps5_gauge *g, const struct ps5_vitals *v) { g->pt_free = v->pt_free; }
static int ps5_gauge_format(char *b, unsigned long l, const struct ps5_gauge *g) { return host_snprintf(b, l, " gg=%u/0/0/0/0/0/0/0", g->pt_free); }
static int ps5_ampr_diag_hb(char *b, unsigned long l, uint64_t td) { return host_snprintf(b, l, " am=4>free"); }
static void lkl_proc_pf_sample_stats(struct lkl_proc_pf_sample_stats *o) { memset(o, 0, sizeof(*o)); }
static uint64_t pf_mem_window_skipped;

static char ring[1 << 16];
static unsigned ring_n;
static void lkl_host_pf_log_write(const char *s, int n) { assert(ring_n + (unsigned)n < sizeof(ring)); memcpy(ring + ring_n, s, (size_t)n); ring_n += (unsigned)n; ring[ring_n] = 0; }

static unsigned enabled;
static int lkl_pf_core_enabled(unsigned bit) { return !!(enabled & bit); }
static struct { unsigned state; } lkl_keep;
static unsigned lkl_ld32(const unsigned *p) { return *p; }
static int ps5_pf_priority(const char *what, int prio) { (void)what; (void)prio; return 1; }

static uint64_t fake_tsc;
static uint64_t tsc_step_ms = 50;
static uint64_t pf_tsc(void) { fake_tsc += tsc_step_ms * PF_TSC_KHZ; return fake_tsc; }

/* pf: only the fields the extracted functions touch */
struct pf_bank { int unused; };
static struct {
    struct pf_bank bank[2];
    void *allocation;
    unsigned stop, wake;
    uint64_t armed_start_plus1;
    lkl_thread_t coordinator, printer, hb, gc;
} pf;

static unsigned waits[64], nwaits, wait_budget;
static int pf_wait(unsigned ms) { waits[nwaits++ % 64] = ms; return wait_budget && nwaits < wait_budget; }
static void pf_signal_printer(void) { }
static void lkl_host_wake(void *p) { (void)p; }
static int joins;
static int lkl_host_thread_join_bounded(lkl_thread_t t, unsigned ms) { (void)t; (void)ms; joins++; return 0; }

static const char *created[8];
static void *created_fn[8];
static unsigned ncreated;
static lkl_thread_t host_thread_create_named(void (*fn)(void *), void *arg, const char *name)
{
    (void)arg;
    created[ncreated] = name;
    created_fn[ncreated] = (void *)fn;
    return (lkl_thread_t)(uintptr_t)(++ncreated * 16);
}
static unsigned (*ps5_gpuhang_report)(void);                /* weak in the core: ps5_diag is linked only into some builds */
static unsigned gpuhang_none(void) { return 0; }
static void pf_gc(void *unused) { (void)unused; }
static int windows_started;
static int pf_start_windows(void) { windows_started++; pf.allocation = (void *)1; pf.printer = (lkl_thread_t)1; if (enabled & LKL_PF_CORE_COORD) pf.coordinator = (lkl_thread_t)2; return 0; }

static unsigned crash_reports, crash_active;
static unsigned crash_report(void (*sink)(const char *s, int n))
{
    crash_reports++;
    if (!crash_active)
        return 0;
    sink("\npf core crash n=1 state=2 panicstr=0 owner=0 tsc=1 text=0 lbr=0\n", 64);
    return 2;
}
static unsigned (*const ps5_panicdiag_crash_report_p)(void (*)(const char *, int)) = crash_report;
#define ps5_panicdiag_crash_report ps5_panicdiag_crash_report_p

static struct { uint64_t coord_n, ticks, enter_tsc, td, seq; unsigned coord_step, stage, idx, n, tid; } hb;

''' + function(PF, 'pf_running') + '\n' + function(PF, 'pf_core_bits') + '\n' + function(PF, 'pf_gauge_sample') + '\n' + function(PF, 'pf_hb_emit') + '\n' + \
    function(PF, 'pf_hb_emit_nowin') + '\n' + function(PF, 'pf_vit_emit') + '\n' + function(PF, 'pf_crash_sink') + '\n' + function(PF, 'pf_crash_check') + '\n' + \
    function(PF, 'pf_hb') + '\n' + function(PF, 'lkl_pf_quiesce') + '\n' + function(PF, 'lkl_pf_start') + r'''

static unsigned count(const char *needle)
{
    unsigned n = 0;
    for (const char *p = ring; (p = strstr(p, needle)); p += strlen(needle))
        n++;
    return n;
}

static void reset(unsigned mask)
{
    memset(&pf, 0, sizeof(pf));
    memset(&hb, 0, sizeof(hb));
    ring_n = 0; ring[0] = 0; nwaits = 0; wait_budget = 0; ncreated = 0; windows_started = 0; joins = 0; fake_tsc = 0;
    crash_reports = crash_active = 0;
    enabled = mask;
    lkl_keep.state = LKL_STATE_RUNNING;
}

int main(void)
{
    /* pf=gasp alone: lkl_pf_start makes the hb thread and nothing else */
    reset(LKL_PF_CORE_GASP);
    pf.stop = 1;                                        /* left over from an earlier stop */
    assert(lkl_pf_start() == 0);
    assert(windows_started == 0 && pf.allocation == 0 && pf.printer == 0 && pf.coordinator == 0);
    assert(ncreated == 1 && !strcmp(created[0], "lkl-pf-hb") && created_fn[0] == (void *)pf_hb && pf.hb != 0);
    assert(pf.stop == 0);
    assert(lkl_pf_start() == 0 && ncreated == 1);       /* idempotent */

    /* the GPU hang watch has a thread of its own, with every pf layer off; quiesce joins it */
    reset(0);
    ps5_gpuhang_report = gpuhang_none;
    assert(lkl_pf_start() == 0 && ncreated == 1 && created_fn[0] == (void *)pf_gc && pf.gc != 0 && pf.hb == 0);
    joins = 0;
    assert(lkl_pf_quiesce() == 0 && joins == 1 && pf.gc == 0);
    ps5_gpuhang_report = 0;
    reset(LKL_PF_CORE_GASP);
    assert(lkl_pf_start() == 0 && ncreated == 1);

    /* the thread, run as the host would: window-less lines on the idle cadence, vitals every second pass (50 ms passes, 100 ms cadence), crash detector each pass */
    wait_budget = 6;
    pf_hb(0);
    assert(count("\npf core hb ") == 6 && count("nowin=1") == 6 && count("w=0 o=0") == 6);
    assert(count("\npf core vit ") == 3);                   /* vitals every PF_VIT_MS */
    assert(count(" cs=") == 0 && count(" ss=") == 0 && count(" mw=") == 0 && count(" sc=") == 0 && count(" t=") == 0);      /* no coordinator or sampler fields */
    assert(strstr(ring, "pfm=10 ") && strstr(ring, " gg=77/0/0/0/0/0/0/0 am=4>free"));
    assert(crash_reports == 6);
    for (unsigned i = 0; i < 6; i++)
        assert(waits[i] == PF_HB_IDLE_MS);
    {   /* sequence numbers are consecutive */
        const char *p = ring;
        unsigned long long k = ~0ull;
        for (int i = 0; i < 6; i++) {
            unsigned long long v;
            const char *at = strstr(p, "\npf core hb ");
            assert(at && sscanf(strstr(at, " k=") + 3, "%llu", &v) == 1);
            assert(k == ~0ull || v == k + 1);
            k = v;
            p = at + 5;
        }
    }

    /* a crash report shortens the pause to the crash cadence and its lines reach the ring */
    ring_n = 0; ring[0] = 0; nwaits = 0; wait_budget = 3; crash_active = 1;
    pf_hb(0);
    assert(count("\npf core crash ") == 3);
    for (unsigned i = 0; i < 3; i++)
        assert(waits[i] == PF_CRASH_MS);

    /* nothing runs before RUNNING and stops when the state leaves it; BOOTING polls the detector every ms */
    ring_n = 0; ring[0] = 0; nwaits = 0; wait_budget = 3; crash_reports = 0; crash_active = 0;
    lkl_keep.state = LKL_STATE_BOOTING;
    pf_hb(0);
    assert(count("\npf core hb ") == 0 && crash_reports == 3 && waits[0] == 1);

    /* stop: a gasp-only pf (no allocation) still joins the hb thread */
    lkl_keep.state = LKL_STATE_RUNNING;
    assert(lkl_pf_quiesce() == 0 && joins == 1 && pf.hb == 0 && pf.stop == 1);
    assert(lkl_pf_quiesce() == 0 && joins == 1);        /* nothing left: no second join */

    /* the windowed configurations: unchanged shape, now one hb thread through lkl_pf_start */
    reset(LKL_PF_CORE_REC | LKL_PF_CORE_COORD | LKL_PF_CORE_PROF | LKL_PF_CORE_HOSTWAIT | LKL_PF_CORE_GASP);
    assert(lkl_pf_start() == 0 && windows_started == 1 && ncreated == 1 && pf.coordinator != 0 && pf.hb != 0);
    assert(lkl_pf_start() == 0 && ncreated == 1);
    reset(LKL_PF_CORE_COORD);                           /* an old launcher: pf=core_coord, no gasp bit: the coordinator still gets its hb */
    assert(lkl_pf_start() == 0 && windows_started == 1 && ncreated == 1 && pf.hb != 0);
    reset(LKL_PF_CORE_REC);                             /* recorder only: windows machinery, no hb (as before) */
    assert(lkl_pf_start() == 0 && windows_started == 1 && ncreated == 0 && pf.hb == 0);
    reset(LKL_PF_CORE_REC | LKL_PF_CORE_GASP);          /* recorder + gasp: printer, no coordinator, hb window-less */
    assert(lkl_pf_start() == 0 && windows_started == 1 && pf.coordinator == 0 && pf.hb != 0);
    wait_budget = 1;
    pf_hb(0);
    assert(count("nowin=1") == 1 && count("pfm=11 ") == 1);

    /* windowed hb: the coordinator-shaped line, with the gasp bit in pfm */
    reset(LKL_PF_CORE_COORD | LKL_PF_CORE_GASP);
    pf.coordinator = (lkl_thread_t)2;
    wait_budget = 3;
    tsc_step_ms = 1000;
    pf_hb(0);
    assert(count(" cs=") >= 1 && count("nowin") == 0 && strstr(ring, "pfm=14 "));
    puts("ps5_pf_gasp_host: OK");
    return 0;
}
'''

# the stop path of a gasp-only pf is a source contract (lkl_pf_stop needs the whole bank model)
stop = PF[PF.index('\nlkl_pf_stop(void)'):]
stop = stop[:stop.index('\n}\n')]
assert 'return pf.hb || pf.gc ? lkl_pf_quiesce() : 0;' in stop
assert 'if (!pf.allocation && !pf.hb && !pf.gc)' in function(PF, 'lkl_pf_quiesce')

with tempfile.TemporaryDirectory(prefix='ps5-pf-gasp-') as directory:
    source = Path(directory) / 'pf.c'
    binary = Path(directory) / 'pf'
    source.write_text(fixture)
    subprocess.run(['cc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter', '-Wno-unused-variable',
                    '-fsanitize=address,undefined', str(source), '-o', str(binary)], check=True)
    run = subprocess.run([str(binary)], capture_output=True, text=True)
    assert run.returncode == 0 and 'ps5_pf_gasp_host: OK' in run.stdout, run.stdout + run.stderr
print('ps5_pf_gasp_host: passed')
