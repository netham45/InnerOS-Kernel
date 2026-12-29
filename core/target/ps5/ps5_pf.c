/* PS5 per-frame capture: bounded producer rings drained into the PF log/TCP channel. */
#include "host_internal.h"
#include "host_ops_decl.h"
#include "lkl_keep.h"
#include "lkl_pf.h"
#include "lkl_proc.h"
#include "lkl_vec.h"
#include "ps5_pri.h"
#include "ps5_risk.h"
#include "ps5_vitals.h"
#include "ps5_ampr_diag.h"
#include "../ps5_diag/ps5_panicdump.h"

#if LKL_TARGET_PF

/* A 125 ms window carries 8-15k records under load. Rings hold a whole window
 * until the paced printer has shipped it (PF_BUDGET_BPS), so a window arrives
 * complete instead of being cut at 256 in-flight slots. */
#define PF_RECORDS 16384u
#define PF_CPU_RESERVED 1024u
#define PF_EVENT_RECORDS (PF_RECORDS - PF_CPU_RESERVED)
#define PF_THIN_AT PF_COUNT_MASK /* ring recycling, never thin solely by ticket count */
#define PF_THIN_FACTOR 4u
#define PF_KEEP_LONG_NS 1000000ULL
#define PF_BANKS 2u
#define PF_PATHS 64u
#define PF_TASKS 4096u
/* Endpoint snapshots close first; keep their rows plus the profiler allowance. */
#define PF_CLOSED_ROWS (PF_TASKS + 1u + (unsigned)PF_MAX_LINES)
#define PF_TID_SLOTS (2u * (PF_RECORDS + PF_CLOSED_ROWS))
/* Printer-side byte budget on the PF channel (wire bytes). The core log ring
 * holds 256 KiB and the frontend relay drops a lagging client, so bursts are
 * paced rather than dumped at ring speed. */
#define PF_BUDGET_BPS (256u * 1024u)
#define PF_BUDGET_BURST (32 * 1024)
/* The frontend relay ring is 256 lines whatever their length, and window
 * metadata (thr, path) lines are ~100 bytes: charge every line at least this
 * many bytes, so the line rate is bounded too (BPS/512 = 512 lines/s). */
#define PF_LINE_COST_MIN 512u
/* A closed bank must be shipped within this long; the remainder is evicted and
 * counted per kind so the bank is free before its next use. */
#define PF_HOLD_MS 3000u
#define PF_LINE_BARE 960u
#define PF_LINE_SIZE (PF_LINE_BARE + 3u) /* separator, text, LF, NUL */
/* Leave room for the largest decimal window number, count and envelope. */
#define PF_PACK_RAW ((PF_LINE_BARE - 40u) / 4u * 3u)
#define PF_PATH_PART ((PF_LINE_BARE - 96u) / 3u)
#define PF_KIND_LIMIT 0x70au
#define PF_DROP_FIRST (PF_LINE_BARE - 512u) /* room for sampling/overrun metadata */
#define PF_DROP_NEXT (PF_LINE_BARE - 56u)
#define NS_PER_MS 1000000ULL
#define PF_CLOCK_THREAD_CPUTIME_ID 14 /* FreeBSD sys/sys/_clock_id.h */
#define LU(x) ((unsigned long long)(x))

_Static_assert(PF_WINDOW_TSC > 0 && PF_WINDOW_TSC < PF_PERIOD_TSC, "PF window geometry");
_Static_assert(PF_MAX_LINES >= 2, "PF needs room for win and clock metadata");
_Static_assert(PF_BANKS * PF_RECORDS * 48u <= 2u * 1024u * 1024u,
               "PF producer banks must stay in bounded MiB-scale native memory");
_Static_assert(PF_EVENT_RECORDS + PF_CPU_RESERVED == PF_RECORDS &&
               PF_CLOSED_ROWS >= PF_TASKS + 1u, "PF admission and endpoint capacities");

extern unsigned long long lkl_pf_guest_tsc_mult(void);
extern void lkl_pf_guest_clocks(unsigned long long out[2]);
extern int lkl_pf_group_target(uint32_t tgid);
extern struct lkl_ktask *vec_ktask_of(void *td);
extern uint64_t lkl_pf_sampler_overruns(void);
extern uint64_t lkl_pf_sampler_stretched_ticks(void);
extern void lkl_pf_mem_window(uint32_t btid);
/* Windows whose lkl_pf_mem_window pass was skipped because the coordinator woke after the window had already ended. */
static uint64_t pf_mem_window_skipped;

enum {
#define PF_KIND(name, value, fields) PF_ID_##name = value,
#include "lkl_pf_kinds_infra.h"
#if __has_include("lkl_pf_kinds_cpu.h")
#include "lkl_pf_kinds_cpu.h"
#endif
#if __has_include("lkl_pf_kinds_wait.h")
#include "lkl_pf_kinds_wait.h"
#endif
#if __has_include("lkl_pf_kinds_sys.h")
#include "lkl_pf_kinds_sys.h"
#endif
#if __has_include("lkl_pf_kinds_gpu.h")
#include "lkl_pf_kinds_gpu.h"
#endif
#if __has_include("lkl_pf_kinds_drm.h")
#include "lkl_pf_kinds_drm.h"
#endif
#if __has_include("lkl_pf_kinds_mem.h")
#include "lkl_pf_kinds_mem.h"
#endif
#include "lkl_pf_kinds_net.h"
#undef PF_KIND
};

/* In one atomic word, admission and slot reservation share the same window
 * generation. A writer preempted before its CAS cannot reserve in a later
 * window. At close, no producer can claim another slot in this window. */
#define PF_CLOSED (UINT64_C(1) << 31)
#define PF_COUNT_MASK (PF_CLOSED - 1)
#define PF_EPOCH(w) (((w) + 1) << 32)

struct pf_admission {
    uint64_t tickets;
    unsigned finished;
};

struct pf_path {
    uint64_t hash;
    unsigned len;  /* release-published byte count including NUL, 0 while copied */
    char bytes[PF_PATH_MAX];
};

struct pf_cpu_stamp {
    uint64_t ns, at;
    uint32_t tid;
};

enum {
    PF_BANK_FREE, PF_BANK_OPEN, PF_BANK_READY, PF_BANK_DRAINING, PF_BANK_PRINTED,
};

struct pf_bank {
    struct pf_admission records, cpu_records, paths;
    struct lkl_pf_record *row;
    unsigned char ready[PF_RECORDS];
    unsigned overflow[PF_KIND_LIMIT];
    struct pf_path path[PF_PATHS];
    uint64_t w, start_ns, end_ns, released_tsc, ready_tsc, clock_host_ns, clock_tsc;
    unsigned long long clocks[2];
    uint64_t sampler_overruns;
    uint64_t sampler_stretched_ticks;
    uint64_t sampled_at;
    unsigned thinned;
    unsigned phase, total, cpu_total, path_total, prefix, cpu_prefix;
    unsigned consumed, cpu_consumed, streamed;
    struct lkl_pf_record cpu_pc[PF_MAX_LINES];
    unsigned cpu_pc_count;
    /* Endpoint CPU samples are native-TID keyed, not process ki_runtime. */
    struct pf_cpu_stamp cpu_start[2 * PF_TASKS], cpu_end[PF_TASKS];
    uint64_t cpu_start_ns, cpu_end_ns;
    unsigned cpu_end_count, cpu_start_total, cpu_end_total;
    /* INFRA_GAUGE close sample: the coordinator fills it at the window end, the printer emits it as a closed row (a record after the end is refused). */
    struct ps5_gauge gauge_close;
    uint64_t gauge_close_ns;
    unsigned gauge_close_ok;
};

static struct {
    struct pf_bank bank[PF_BANKS];
    struct lkl_pf_record *allocation;
    uint64_t ns_mult_q32, tsc_mult_q40, ns_bias, skipped;
    uint64_t armed_start_plus1; /* sole coordinator writer until teardown joins it */
    unsigned stop, wake;
    lkl_thread_t coordinator, printer, hb, gc;
} pf;

/* Reader-only state; the resolver can add metadata but cannot touch or
 * reorder the input rows. It runs after admission to the window is sealed. */
static struct {
    struct pf_bank *bank;
    uint64_t w, base;
    unsigned n, path_safe;
    struct lkl_pf_record row[PF_CLOSED_ROWS];
    struct lkl_snap_task tasks[PF_TASKS];
    struct pf_tid {
        uint32_t tid, task, identity;
    } tids[PF_TID_SLOTS];
    unsigned tid_order[PF_RECORDS + PF_CLOSED_ROWS];
    unsigned ntids;
    unsigned base_drops[PF_KIND_LIMIT], drops[PF_KIND_LIMIT];
    unsigned order[2][PF_RECORDS + PF_CLOSED_ROWS];
    unsigned line_end[PF_MAX_LINES];
    unsigned char packed[PF_PACK_RAW];
    char line[PF_LINE_SIZE];
} dump;
/* Only the coordinator uses this scratch; never allocate on a kernel stack. */
static struct lkl_snap_task cpu_snapshot[PF_TASKS];
static lkl_u64 cpu_snapshot_at[PF_TASKS];

static lkl_u64
pf_snapshot_now(void)
{
    return lkl_pf_now_ns();
}

static uint64_t
pf_tsc(void)
{
    uint32_t lo, hi;

    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

uint64_t
lkl_pf_now_ns(void)
{
    /* Native nanouptime(), as used by host CLOCK_MONOTONIC. The core calls
     * it directly in kernel context, not through clock_gettime/syscall. */
    return host_cold() ? 0 : host_op_time();
}

static inline uint64_t
pf_scale_ns(uint64_t tsc, uint64_t mult)
{
    return (uint64_t)(((__uint128_t)tsc * mult) >> 32);
}

static void
pf_init_clock(void)
{
    uint64_t mult = lkl_pf_guest_tsc_mult();
    uint64_t quot, rem;

    if (!mult)
        mult = ((NS_PER_MS << 32) + PF_TSC_KHZ / 2) / PF_TSC_KHZ;

    /* Rounded Q40 reciprocal of the Q32 forward scale, without 128-bit
     * division: split 2^72 as (UINT64_MAX + 1) << 8. */
    quot = UINT64_MAX / mult;
    rem = UINT64_MAX % mult;
    __atomic_store_n(&pf.ns_mult_q32, mult, __ATOMIC_RELAXED);
    __atomic_store_n(&pf.tsc_mult_q40,
                     (quot << 8) + (((rem + 1) << 8) + mult / 2) / mult,
                     __ATOMIC_RELAXED);
}

uint64_t
lkl_pf_tsc_ns(uint64_t tsc)
{
    uint64_t mult = __atomic_load_n(&pf.ns_mult_q32, __ATOMIC_RELAXED);

    return tsc && mult ? pf_scale_ns(tsc, mult) +
        __atomic_load_n(&pf.ns_bias, __ATOMIC_RELAXED) : 0;
}

uint32_t
lkl_pf_td_tid(unsigned long td)
{
    return !td || host_cold() ? 0 :
        *(const uint32_t *)(td + host_kabi->thread_td_tid);
}

uint32_t
lkl_pf_btid(void)
{
    return host_cold() ? 0 : lkl_pf_td_tid((unsigned long)host_curthread());
}
/* A native PF thread owns its slot after the initial TID claim. Kernel code
 * has no portable C TLS; this fixed table avoids allocation in hot loops. */
#define PF_NATIVE_SLOTS 8192u
static struct pf_native_sample {
    uint64_t last_tsc, last_ns, last_cpu, window;
    uint32_t tid;
    void *td; /* distinguish a BSD TID reused by a new native thread */
} native_cpu[PF_NATIVE_SLOTS];
_Static_assert(sizeof(pf) + sizeof(dump) + sizeof(cpu_snapshot) +
               sizeof(native_cpu) + PF_BANKS * PF_RECORDS *
               sizeof(struct lkl_pf_record) < 8u * 1024u * 1024u,
               "core PF native state exceeds its bounded footprint");


void
lkl_pf_thread_cpu_tick(unsigned role)
{
    struct { int64_t sec, nsec; } stamp;
    struct pf_native_sample *sample = NULL;
    uint64_t tsc, w, cpu, now;
    uint32_t tid;
    void *td;

    if (!lkl_pf_active() || !HK(kern_clock_gettime))
        return;
    td = host_curthread();
    tid = lkl_pf_td_tid((unsigned long)td);
    if (!tid)
        return;
    tsc = pf_tsc();
    w = tsc / PF_PERIOD_TSC;
    unsigned slot = (tid * 2654435761u) & (PF_NATIVE_SLOTS - 1);
    for (unsigned n = 0; n < PF_NATIVE_SLOTS; ++n) {
        sample = &native_cpu[slot];
        uint32_t found = __atomic_load_n(&sample->tid, __ATOMIC_ACQUIRE);
        if (found == tid)
            break;
        if (!found && __atomic_compare_exchange_n(&sample->tid, &found, tid, 0,
                                                   __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            break;
        sample = NULL;
        slot = (slot + 1) & (PF_NATIVE_SLOTS - 1);
    }
    if (!sample || (sample->td == td && sample->window == w &&
                    tsc - sample->last_tsc < PF_TSC_KHZ))
        return;
    /* The loader pins kern_clock_gettime; unavailable firmware clocks simply
     * leave a sample absent rather than fabricating wall-time CPU. */
    if (HK(kern_clock_gettime)(td, PF_CLOCK_THREAD_CPUTIME_ID, &stamp) != 0 ||
        stamp.sec < 0 || stamp.nsec < 0 || stamp.nsec >= 1000000000)
        return;
    cpu = (uint64_t)stamp.sec * 1000000000ULL + (uint64_t)stamp.nsec;
    now = lkl_pf_tsc_ns(tsc);
    if (sample->td == td && sample->window == w &&
        now >= sample->last_ns && cpu >= sample->last_cpu)
        lkl_pf_rec(PF_ID_THR_CPU, tid, sample->last_ns, now,
                   role, cpu - sample->last_cpu, cpu);
    sample->last_tsc = tsc;
    sample->last_ns = now;
    sample->last_cpu = cpu;
    sample->window = w;
    sample->td = td;
}

int
lkl_pf_target_for(const struct lkl_ktask *kt)
{
    return kt && lkl_pf_group_target(kt->pf_global_tgid);
}

int
lkl_pf_target_td(void *td)
{
    return td && td == host_curthread() &&
        lkl_ld32(&lkl_keep.state) == LKL_STATE_RUNNING &&
        lkl_pf_target_for(vec_ktask_of(td));
}

int
lkl_pf_current_target(void)
{
    return !host_cold() && lkl_pf_target_td(host_curthread());
}

static inline struct pf_bank *
pf_bank_for(uint64_t w)
{
    return &pf.bank[w % PF_BANKS];
}

static inline uint64_t
pf_ns_tsc(uint64_t ns)
{
    uint64_t unbiased = ns - __atomic_load_n(&pf.ns_bias, __ATOMIC_RELAXED);
    uint64_t mult = __atomic_load_n(&pf.tsc_mult_q40, __ATOMIC_RELAXED);

    return (uint64_t)(((__uint128_t)unbiased * mult) >> 40);
}

uint64_t
lkl_pf_window(uint64_t t)
{
    return t ? pf_ns_tsc(t) / PF_PERIOD_TSC : 0;
}

int
lkl_pf_active(void)
{
    uint64_t armed = __atomic_load_n(&pf.armed_start_plus1, __ATOMIC_ACQUIRE);

    return lkl_pf_core_enabled(LKL_PF_CORE_REC) && armed &&
        __builtin_ia32_rdtsc() - (armed - 1) < PF_WINDOW_TSC;
}

static inline int
pf_sample_window(uint64_t t, uint64_t *w)
{
    uint64_t tsc;

    if (!t)
        return 0;
    tsc = pf_ns_tsc(t);
    *w = tsc / PF_PERIOD_TSC;
    return tsc - *w * PF_PERIOD_TSC < PF_WINDOW_TSC;
}

int
lkl_pf_on(uint64_t t)
{
    uint64_t w;

    return pf_sample_window(t, &w) &&
        (__atomic_load_n(&pf_bank_for(w)->records.tickets, __ATOMIC_RELAXED) &
         ~PF_COUNT_MASK) == PF_EPOCH(w) &&
        (lkl_pf_core_enabled(LKL_PF_CORE_REC) ||
         lkl_pf_core_enabled(LKL_PF_CORE_PROF));
}
static void pf_signal_printer(void);
static int pf_claim(struct pf_admission *a, uint64_t w);

/* Ring recycling replaces the former half-bank sampling threshold. */
static int
pf_thinning(struct pf_bank *bank, uint64_t w)
{
    uint64_t state = __atomic_load_n(&bank->records.tickets, __ATOMIC_RELAXED);
    uint64_t at = 0;

    if ((state & ~PF_COUNT_MASK) != PF_EPOCH(w) ||
        (state & PF_COUNT_MASK) < PF_THIN_AT)
        return 0;
    if (!__atomic_load_n(&bank->sampled_at, __ATOMIC_RELAXED))
        __atomic_compare_exchange_n(&bank->sampled_at, &at, lkl_pf_now_ns(), 0,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    return 1;
}

/* Stable per-thread/per-span selection; joined WAIT_OUT/PATH share a key. */
static int
pf_thin_keep(uint32_t tid, uint64_t t0, uint64_t t1)
{
    uint64_t x = t0 ^ (t1 << 17) ^ ((uint64_t)tid << 32);

    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return ((x ^ (x >> 31)) & (PF_THIN_FACTOR - 1)) == 0;
}

static int
pf_thin_record(struct pf_bank *bank, uint64_t w, uint32_t kind, uint32_t tid,
               uint64_t t0, uint64_t t1)
{
    int drop = 0;

    if ((kind != PF_ID_TOKEN_SPAN && kind != PF_ID_WAIT_OUT &&
         kind != PF_ID_WAIT_PATH) || t1 < t0 || t1 - t0 >= PF_KEEP_LONG_NS ||
        pf_claim(&bank->paths, w) < 0)
        return 0;
    if (pf_thinning(bank, w) &&
        t0 >= __atomic_load_n(&bank->sampled_at, __ATOMIC_RELAXED) &&
        !pf_thin_keep(tid, t0, t1)) {
        __atomic_fetch_add(&bank->thinned, 1, __ATOMIC_RELAXED);
        drop = 1;
    }
    __atomic_fetch_add(&bank->paths.finished, 1, __ATOMIC_RELEASE);
    return drop;
}

int
lkl_pf_sample_bundle(uint64_t t0, uint64_t t1, unsigned ordinal, int error)
{
    uint64_t w;
    struct pf_bank *bank;
    int keep;

    if (!lkl_pf_core_enabled(LKL_PF_CORE_REC) ||
        error || (t1 >= t0 && t1 - t0 >= PF_KEEP_LONG_NS))
        return 1;
    if (!pf_sample_window(t0, &w) && !pf_sample_window(t1, &w))
        return 1;
    bank = pf_bank_for(w);
    if (pf_claim(&bank->paths, w) < 0)
        return 1;
    keep = !pf_thinning(bank, w) || (ordinal & (PF_THIN_FACTOR - 1)) == 0;
    __atomic_fetch_add(&bank->paths.finished, 1, __ATOMIC_RELEASE);
    return keep;
}

void
lkl_pf_sample_drop(uint64_t t, unsigned count)
{
    uint64_t w;
    struct pf_bank *bank;

    if (!lkl_pf_core_enabled(LKL_PF_CORE_REC) || !pf_sample_window(t, &w))
        return;
    bank = pf_bank_for(w);
    if (pf_claim(&bank->paths, w) < 0)
        return;
    __atomic_fetch_add(&bank->thinned, count, __ATOMIC_RELAXED);
    __atomic_fetch_add(&bank->paths.finished, 1, __ATOMIC_RELEASE);
}


static int
pf_claim(struct pf_admission *a, uint64_t w)
{
    const uint64_t epoch = PF_EPOCH(w);
    uint64_t state = __atomic_load_n(&a->tickets, __ATOMIC_RELAXED);

    do {
        if ((state & ~PF_COUNT_MASK) != epoch || (state & PF_COUNT_MASK) == PF_COUNT_MASK)
            return -1;
    } while (!__atomic_compare_exchange_n(&a->tickets, &state, state + 1, 1,
                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
    return (int)(state & PF_COUNT_MASK);
}
static int
pf_claim_ring(struct pf_admission *a, unsigned *consumed, unsigned capacity,
              uint64_t w)
{
    uint64_t state = __atomic_load_n(&a->tickets, __ATOMIC_RELAXED);
    do {
        if ((state & ~PF_COUNT_MASK) != PF_EPOCH(w) ||
            (state & PF_COUNT_MASK) -
                __atomic_load_n(consumed, __ATOMIC_ACQUIRE) >= capacity)
            return -1;
    } while (!__atomic_compare_exchange_n(&a->tickets, &state, state + 1, 1,
                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
    return (int)(state & PF_COUNT_MASK);
}


static inline __attribute__((always_inline)) void
pf_store_row(struct lkl_pf_record *row, uint32_t kind, uint32_t tid, uint64_t t0,
             uint64_t t1, uint64_t a, uint64_t b, uint64_t c)
{
    row->t0 = t0;
    row->t1 = t1 < t0 ? t0 : t1;
    row->kind = kind;
    row->tid = tid;
    row->a = a;
    row->b = b;
    row->c = c;
}

void
lkl_pf_rec(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
           uint64_t a, uint64_t b, uint64_t c)
{
    struct pf_bank *bank = NULL;
    uint64_t w;
    if (!lkl_pf_core_enabled(LKL_PF_CORE_REC))
        return;
    int i = -1;
    if (!t0)
        t0 = t1;

    if (pf_sample_window(t0, &w)) {
        bank = pf_bank_for(w);
        if (kind != PF_ID_THR_CPU && pf_thin_record(bank, w, kind, tid, t0, t1))
            return;
        i = kind == PF_ID_THR_CPU ?
            pf_claim_ring(&bank->cpu_records, &bank->cpu_consumed, PF_CPU_RESERVED, w) :
            pf_claim_ring(&bank->records, &bank->consumed, PF_EVENT_RECORDS, w);
    }
    if (i < 0 && t1 > t0 && pf_sample_window(t1, &w)) {
        bank = pf_bank_for(w);
        if (kind != PF_ID_THR_CPU && pf_thin_record(bank, w, kind, tid, t0, t1))
            return;
        i = kind == PF_ID_THR_CPU ?
            pf_claim_ring(&bank->cpu_records, &bank->cpu_consumed, PF_CPU_RESERVED, w) :
            pf_claim_ring(&bank->records, &bank->consumed, PF_EVENT_RECORDS, w);
    }
    if (i < 0) {
        if (bank && (__atomic_load_n(kind == PF_ID_THR_CPU ?
                                     &bank->cpu_records.tickets : &bank->records.tickets,
                                     __ATOMIC_RELAXED) &
                     ~PF_COUNT_MASK) == PF_EPOCH(w))
            __atomic_fetch_add(&bank->overflow[kind < PF_KIND_LIMIT ? kind : 0],
                               1, __ATOMIC_RELAXED);
        return;
    }
    const int cpu = kind == PF_ID_THR_CPU;
    const unsigned cap = cpu ? PF_CPU_RESERVED : PF_EVENT_RECORDS;
    unsigned slot = (cpu ? PF_EVENT_RECORDS : 0) + (unsigned)i % cap;
    pf_store_row(&bank->row[slot], kind, tid, t0, t1, a, b, c);
    __atomic_store_n(&bank->ready[slot], 1, __ATOMIC_RELEASE);
    if ((unsigned)i == __atomic_load_n(cpu ? &bank->cpu_consumed :
                                       &bank->consumed, __ATOMIC_ACQUIRE))
        pf_signal_printer();
}

static uint64_t
pf_intern_path(struct pf_bank *bank, const char *path)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    unsigned len = 0;

    if (!path || !*path)
        return 0;
    do {
        hash = (hash ^ (unsigned char)path[len++]) * UINT64_C(1099511628211);
    } while (len < PF_PATH_MAX && path[len - 1]);
    if (path[len - 1])
        return 0;
    if (!hash)
        hash = 1;
    for (unsigned i = 0; i < PF_PATHS; ++i) {
        struct pf_path *p = &bank->path[(hash + i) % PF_PATHS];
        uint64_t old = __atomic_load_n(&p->hash, __ATOMIC_RELAXED);
        unsigned n;

        if (!old && __atomic_compare_exchange_n(&p->hash, &old, hash, 0,
                                                 __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            lkl_host_memcpy(p->bytes, path, len);
            __atomic_store_n(&p->len, len, __ATOMIC_RELEASE);
            return hash;
        }
        if (old != hash)
            continue;
        n = __atomic_load_n(&p->len, __ATOMIC_ACQUIRE);
        if (!n)  /* another writer publishes this path; don't spin in the guest */
            return hash;
        if (n != len)
            return 0;
        for (unsigned j = 0; j < len; ++j)
            if (p->bytes[j] != path[j])
                return 0;
        return hash;
    }
    return 0;
}

uint64_t
lkl_pf_path(uint64_t t, const char *path)
{
    struct pf_bank *bank;
    uint64_t w, hash;

    if (!lkl_pf_core_enabled(LKL_PF_CORE_REC))
        return 0;
    if (!pf_sample_window(t, &w))
        return 0;
    bank = pf_bank_for(w);
    if (pf_claim(&bank->paths, w) < 0)
        return 0;
    hash = pf_intern_path(bank, path);
    __atomic_fetch_add(&bank->paths.finished, 1, __ATOMIC_RELEASE);
    return hash;
}

void
lkl_pf_closed_rec(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
                  uint64_t a, uint64_t b, uint64_t c)
{
    if (dump.n == PF_CLOSED_ROWS) {
        dump.base_drops[kind < PF_KIND_LIMIT ? kind : 0]++;
        return;
    }
    pf_store_row(&dump.row[dump.n++], kind, tid, t0, t1, a, b, c);
}

uint64_t
lkl_pf_closed_path(uint64_t t, const char *path)
{
    (void)t;
    return dump.path_safe ? pf_intern_path(dump.bank, path) : 0;
}

static inline const struct lkl_pf_record *
pf_row_at(unsigned index)
{
    return index < PF_RECORDS ? &dump.bank->row[index] : &dump.row[index - PF_RECORDS];
}

static unsigned
pf_tid_slot(unsigned tid)
{
    unsigned i = (tid * 2654435761u) % PF_TID_SLOTS;

    while (dump.tids[i].tid && dump.tids[i].tid != tid)
        if (++i == PF_TID_SLOTS)
            i = 0;
    return i;
}

static void
pf_note_tid(unsigned tid)
{
    unsigned i;

    if (!tid)
        return;
    i = pf_tid_slot(tid);
    if (!dump.tids[i].tid) {
        dump.tids[i].tid = tid;
        dump.tid_order[dump.ntids++] = i;
    }
}

static void
pf_note_task(unsigned tid, unsigned task)
{
    unsigned i;

    if (!tid)
        return;
    i = pf_tid_slot(tid);
    if (dump.tids[i].tid)
        dump.tids[i].task = task + 1;
}

static int pf_wait(unsigned ms);

static void
pf_thread_snapshot(const unsigned *order, unsigned count)
{
    unsigned n;

    dump.ntids = 0;
    lkl_host_memset(dump.tids, 0, sizeof(dump.tids));
    for (unsigned i = 0; i < count; ++i) {
        pf_note_tid(pf_row_at(order[i])->tid);
        if ((i & 4095u) == 4095u && !pf_wait(1))
            return;
    }
    if (!dump.ntids)
        return;

    for (unsigned i = 0; i < count; ++i) {
        const struct lkl_pf_record *r = pf_row_at(order[i]);
        unsigned btid;

        if (r->kind != PF_ID_THR || !r->tid) {
            if ((i & 4095u) == 4095u && !pf_wait(1))
                return;
            continue;
        }
        dump.tids[pf_tid_slot(r->tid)].identity = order[i] + 1;
        btid = pf_tid_slot((unsigned)(r->a >> 32));
        if (dump.tids[btid].tid)
            dump.tids[btid].identity = order[i] + 1;
        if ((i & 4095u) == 4095u && !pf_wait(1))
            return;
    }
    /* Supplement capture-time identities with the live endpoint snapshot. */
    lkl_host_memset(dump.tasks, 0, sizeof(dump.tasks));
    n = lkl_proc_snapshot_tasks_ex(dump.tasks, PF_TASKS, LKL_SNAP_F_NO_RESIDENT, NULL, NULL);
    if (n > PF_TASKS)
        n = PF_TASKS;
    for (unsigned i = 0; i < n; ++i) {
        pf_note_task((unsigned)dump.tasks[i].linux_tid, i);
        pf_note_task(dump.tasks[i].bsd_tid, i);
    }
}

static int
pf_wait(unsigned ms)
{
    return lkl_host_wait_ms(&pf.stop, 0, ms) == 2;
}

static int pf_wait_until(uint64_t until);

static inline int
pf_can_log(uint64_t tsc)
{
    uint64_t phase = tsc % PF_PERIOD_TSC;
    const uint64_t idle = PF_PERIOD_TSC - PF_WINDOW_TSC;
    const uint64_t guard = idle < 2ULL * PF_TSC_KHZ ? idle / 2 : PF_TSC_KHZ;

    return phase >= PF_WINDOW_TSC && PF_PERIOD_TSC - phase > guard;
}

static int
pf_running(void)
{
    return !__atomic_load_n(&pf.stop, __ATOMIC_ACQUIRE) &&
        lkl_ld32(&lkl_keep.state) == LKL_STATE_RUNNING;
}

static int
pf_wait_inactive(void)
{
    while (pf_running()) {
        uint64_t now = pf_tsc();
        uint64_t start = now - now % PF_PERIOD_TSC;

        if (pf_can_log(now))
            return 1;
        if (now - start >= PF_WINDOW_TSC)
            start += PF_PERIOD_TSC;
        if (!pf_wait_until(start + PF_WINDOW_TSC))
            break;
    }
    return 0;
}

/* Printer-only token bucket over wire bytes: the PF channel is never driven
 * faster than PF_BUDGET_BPS on average or PF_BUDGET_BURST at once. */
static struct {
    uint64_t last_tsc;
    int64_t tokens;
} pace;

static int64_t
pf_tokens(void)
{
    const uint64_t per_us = PF_TSC_KHZ / 1000u;
    uint64_t now = pf_tsc();
    uint64_t us;

    if (!pace.last_tsc) {
        pace.last_tsc = now;
        pace.tokens = PF_BUDGET_BURST;
        return pace.tokens;
    }
    us = now > pace.last_tsc ? (now - pace.last_tsc) / per_us : 0;
    if (us) {
        pace.last_tsc += us * per_us;
        if (us > 1000000u)
            us = 1000000u;
        pace.tokens += (int64_t)(us * PF_BUDGET_BPS / 1000000u);
        if (pace.tokens > PF_BUDGET_BURST)
            pace.tokens = PF_BUDGET_BURST;
    }
    return pace.tokens;
}

static void
pf_spend_at_least(unsigned bytes, unsigned floor)
{
    pace.tokens -= bytes < floor ? floor : bytes;
}

static void
pf_spend(unsigned bytes)
{
    pf_spend_at_least(bytes, PF_LINE_COST_MIN);
}

struct pf_output {
    unsigned lines;
};

/* floor: least pace charge for the line. The 512 B floor bounds the line rate
 * for short lines; packed lines are long and pay their real bytes (floor 0). */
static int
pf_line_cost(struct pf_output *out, unsigned n, unsigned floor)
{
    if (n > PF_LINE_BARE + 2)
        return 0;
    while (pf_wait_inactive()) {
        int wrote;
        int critical;

        if (pf_tokens() <= 0) {
            if (!pf_wait(2))
                return 0;
            continue;
        }
        critical = HK(critical_enter) && HK(critical_exit);
        /* Don't let a deschedule between the idle check and the ring write
         * carry a line over the active boundary. No sleep under critical. */
        if (critical)
            HK(critical_enter)();
        wrote = pf_running() && pf_can_log(pf_tsc());
        if (wrote)
            lkl_host_pf_log_write(dump.line, (int)n);
        if (critical)
            HK(critical_exit)();
        if (wrote) {
            pf_spend_at_least(n, floor);
            out->lines++;
            return 1;
        }
    }
    return 0;
}

static int
pf_line(struct pf_output *out, unsigned n)
{
    return pf_line_cost(out, n, PF_LINE_COST_MIN);
}

static int
pf_print(struct pf_output *out, const char *fmt, ...)
{
    va_list ap;
    int n;

    /* The PF channel carries only complete PF lines. */
    dump.line[0] = '\n';
    va_start(ap, fmt);
    n = host_vsnprintf(dump.line + 1, sizeof(dump.line) - 1, fmt, ap);
    va_end(ap);
    return n > 0 && (unsigned)n < sizeof(dump.line) - 1 && pf_line(out, (unsigned)n + 1);
}

static unsigned
pf_escape_size(unsigned char c)
{
    return c >= ' ' && c < 127 && c != '%' ? 1 : 3;
}

static unsigned
pf_escape_byte(char *dst, unsigned char c)
{
    static const char hex[] = "0123456789abcdef";

    if (pf_escape_size(c) == 1) {
        *dst = (char)c;
        return 1;
    }
    dst[0] = '%';
    dst[1] = hex[c >> 4];
    dst[2] = hex[c & 15];
    return 3;
}

static unsigned
pf_path_parts(const struct pf_path *path, unsigned len)
{
    unsigned encoded = 0;

    if (len <= PF_PATH_PART)
        return 1;
    for (unsigned i = 0; i < len; ++i)
        encoded += pf_escape_size((unsigned char)path->bytes[i]);
    return encoded <= PF_LINE_BARE - 96 ? 1 : (len + PF_PATH_PART - 1) / PF_PATH_PART;
}

static int
pf_print_path(struct pf_output *out, const struct pf_path *path, unsigned len, unsigned parts)
{
    unsigned pos = 0;

    for (unsigned part = 1; part <= parts; ++part) {
        unsigned end = parts > 1 && len - pos > PF_PATH_PART ? pos + PF_PATH_PART : len;
        unsigned n;

        if (parts == 1)
            n = (unsigned)host_snprintf(dump.line, sizeof(dump.line),
                    "\npf core path w=%llu hash=%llu path=", LU(dump.w), LU(path->hash));
        else
            n = (unsigned)host_snprintf(dump.line, sizeof(dump.line),
                    "\npf core path w=%llu hash=%llu part=%u/%u path=",
                    LU(dump.w), LU(path->hash), part, parts);
        while (pos < end) {
            n += pf_escape_byte(dump.line + n, (unsigned char)path->bytes[pos]);
            pos++;
        }
        dump.line[n++] = '\n';
        if (!pf_line(out, n))
            return 0;
    }
    return 1;
}

#define PF_THR_COMM 24u

/* One thread identity: raw (unescaped) comm, at most PF_THR_COMM bytes. */
struct pf_thr_tuple {
    uint32_t gtid, btid, tgid;
    unsigned clen;
    unsigned char comm[PF_THR_COMM];
};

static void
pf_tid_tuple(const struct pf_tid *e, struct pf_thr_tuple *t)
{
    unsigned n = 0;

    if (e->identity) {
        const struct lkl_pf_record *r = pf_row_at(e->identity - 1);

        t->gtid = r->tid;
        t->btid = (unsigned)(r->a >> 32);
        t->tgid = (unsigned)r->a;
        for (unsigned i = 0; i < 16; ++i) {
            unsigned char ch = (unsigned char)((i < 8 ? r->b : r->c) >> (8 * (i % 8)));

            if (!ch)
                break;
            t->comm[n++] = ch;
        }
    } else if (e->task) {
        const struct lkl_snap_task *s = &dump.tasks[e->task - 1];

        t->gtid = (unsigned)s->linux_tid;
        t->btid = s->bsd_tid;
        t->tgid = (unsigned)s->linux_tgid;
        for (unsigned i = 0; i < sizeof(s->comm) && i < PF_THR_COMM && s->comm[i]; ++i)
            t->comm[n++] = (unsigned char)s->comm[i];
    } else {
        /* Native thread IDs start at 100000. Unresolved IDs have no
         * verified peer ID or TGID (guest large PIDs may overlap). */
        unsigned native = e->tid >= 100000u;

        t->gtid = native ? 0 : e->tid;
        t->btid = native ? e->tid : 0;
        t->tgid = 0;
    }
    if (!n)
        t->comm[n++] = '?';
    t->clen = n;
}

static const unsigned *
pf_sort(unsigned n, uint64_t nominal_start)
{
    unsigned *src = dump.order[0], *dst = dump.order[1];
    uint64_t last;

    if (!n) {
        dump.base = nominal_start;
        return src;
    }
    last = dump.base = pf_row_at(src[0])->t0;
    for (unsigned i = 1; i < n; ++i) {
        uint64_t t = pf_row_at(src[i])->t0;

        if (t < dump.base)
            dump.base = t;
        if (t > last)
            last = t;
        if ((i & 4095u) == 4095u && !pf_wait(1))
            return NULL;
    }
    /* Stable radix sort of indices, not 48-byte records. Only visit bytes
     * that vary after rebasing on the oldest start stamp. */
    for (unsigned shift = 0; shift < 64 && (last - dump.base) >> shift; shift += 8) {
        unsigned buckets[256], pos = 0;
        unsigned *tmp;

        lkl_host_memset(buckets, 0, sizeof(buckets));
        for (unsigned i = 0; i < n; ++i) {
            buckets[(unsigned char)((pf_row_at(src[i])->t0 - dump.base) >> shift)]++;
            if ((i & 4095u) == 4095u && !pf_wait(1))
                return NULL;
        }
        for (unsigned i = 0; i < 256; ++i) {
            unsigned count = buckets[i];

            buckets[i] = pos;
            pos += count;
        }
        for (unsigned i = 0; i < n; ++i) {
            dst[buckets[(unsigned char)((pf_row_at(src[i])->t0 - dump.base) >> shift)]++] = src[i];
            if ((i & 4095u) == 4095u && !pf_wait(1))
                return NULL;
        }
        tmp = src;
        src = dst;
        dst = tmp;
    }
    return src;
}

static unsigned
pf_vlen(uint64_t value)
{
    return (63u - (unsigned)__builtin_clzll(value | 1)) / 7 + 1;
}
static int
pf_cpu_record(const struct lkl_pf_record *r)
{
    return r->kind == PF_ID_THR_CPU || r->kind == PF_ID_THR_CPU_COVERAGE;
}

/* Sort order remains chronological. Reserve enough packed bytes for every
 * native CPU delta and endpoint snapshot before selecting ordinary events. */
static unsigned
pf_partition(const unsigned *sorted, unsigned count, unsigned *selected,
             unsigned lines, unsigned protected_count)
{
    uint64_t budget = (uint64_t)lines * (PF_PACK_RAW - 80u);
    uint64_t protected_bytes = (uint64_t)protected_count * 80u;
    uint64_t ordinary = budget > protected_bytes ? budget - protected_bytes : 0;
    uint64_t previous = dump.base;
    unsigned kept = 0;

    for (unsigned i = 0; i < count; ++i) {
        const struct lkl_pf_record *r = pf_row_at(sorted[i]);
        unsigned len = pf_vlen(r->t0 - previous) + pf_vlen(r->t1 - r->t0) +
            pf_vlen(r->kind) + pf_vlen(r->tid) + pf_vlen(r->a) +
            pf_vlen(r->b) + pf_vlen(r->c);

        if (!pf_cpu_record(r)) {
            if (ordinary < len + 10u) {
                dump.drops[r->kind < PF_KIND_LIMIT ? r->kind : 0]++;
                continue;
            }
            ordinary -= len + 10u;
        }
        selected[kept++] = sorted[i];
        previous = r->t0;
        if ((i & 4095u) == 4095u && !pf_wait(1))
            return 0;
    }
    return kept;
}


static unsigned
pf_pack_plan(const unsigned *order, unsigned rows, unsigned budget, unsigned *lines)
{
    unsigned pos = 0;

    *lines = 0;
    while (pos < rows && *lines < budget) {
        uint64_t last = dump.base;
        unsigned bytes = 0;

        while (pos < rows) {
            const struct lkl_pf_record *r = pf_row_at(order[pos]);
            unsigned len = pf_vlen(r->t0 - last) + pf_vlen(r->t1 - r->t0) +
                pf_vlen(r->kind) + pf_vlen(r->tid) + pf_vlen(r->a) + pf_vlen(r->b) + pf_vlen(r->c);

            if (bytes + len > PF_PACK_RAW)
                break;
            pos++;
            if ((pos & 4095u) == 0 && !pf_wait(1))
                return 0;
            bytes += len;
            last = r->t0;
        }
        dump.line_end[(*lines)++] = pos;
    }
    return pos;
}

static unsigned char *
pf_put_varint(unsigned char *p, uint64_t value)
{
    while (value >= 128) {
        *p++ = (unsigned char)(value | 128u);
        value >>= 7;
    }
    *p++ = (unsigned char)value;
    return p;
}

static unsigned
pf_base64(char *dst, const unsigned char *src, unsigned len)
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned n = 0, i = 0;

    while (i < len) {
        unsigned a = src[i++], more = len - i;
        unsigned b = more ? src[i++] : 0;
        unsigned c = more > 1 ? src[i++] : 0;

        dst[n++] = alphabet[a >> 2];
        dst[n++] = alphabet[((a & 3u) << 4) | (b >> 4)];
        dst[n++] = more ? alphabet[((b & 15u) << 2) | (c >> 6)] : '=';
        dst[n++] = more > 1 ? alphabet[c & 63u] : '=';
    }
    return n;
}

/* Thread identities ride `pf core thrb` lines: base64 of packed entries, only
 * what changed since the last window whose thrb lines were all written, plus
 * a full table every PF_THR_REFRESH windows, after a window gap, a failed
 * print or a restart. The slot table mirrors what a decoder holds, so it is
 * advanced only for entries whose line was written.
 *
 * Wire: "pf core thrb w=<w> full=1|base=<w0> p=<i>/<k> <base64>|-". base is the
 * window whose table this one patches; full replaces the table. Entry =
 * uleb(gtid << 1 | delete) uleb(btid) uleb(tgid) uleb(len) comm[len] (raw
 * bytes; a delete has len 0). A tuple is keyed by gtid, or by btid when
 * gtid is 0. Every window sends at least p=1/1 so silence means loss. */
#define PF_THR_REFRESH 16u
#define PF_THR_SLOTS 8192u
#define PF_THR_LIMIT (PF_THR_SLOTS / 4u * 3u)
#define PF_THR_RAW ((PF_LINE_BARE - 72u) / 4u * 3u)
#define PF_THR_LINE_ENTRIES 160u
#define PF_THR_DEAD UINT64_MAX

struct pf_thr_slot {
    uint64_t key, chash;                /* chash 0: the decoder lacks it */
    uint32_t gtid, btid, tgid;
    uint32_t seen, sent;                /* window token of the plan / print pass */
};

struct pf_thr_entry {
    int del, slot;                      /* slot -1: table full, always sent */
    uint64_t hash;
    struct pf_thr_tuple t;
};

struct pf_thr_cursor {
    unsigned i, tomb;
    int pass2;
};

typedef int (*pf_thr_src)(unsigned i, struct pf_thr_tuple *t);
typedef int (*pf_thr_write)(void *ctx, unsigned n);

static struct {
    struct pf_thr_slot slot[PF_THR_SLOTS];
    uint64_t last_w;
    uint32_t token;
    unsigned used, full, synced, age;
} thr;

static void
pf_thr_reset(void)
{
    thr.synced = 0;
    thr.last_w = 0;
}

static uint64_t
pf_thr_key(const struct pf_thr_tuple *t)
{
    return t->gtid ? t->gtid : (1ull << 32) | t->btid;
}

static uint64_t
pf_thr_hash(const struct pf_thr_tuple *t)
{
    uint64_t h = 14695981039346656037ull;
    uint32_t v[3] = { t->gtid, t->btid, t->tgid };

    for (unsigned i = 0; i < 3; ++i)
        for (unsigned s = 0; s < 32; s += 8)
            h = (h ^ ((v[i] >> s) & 255u)) * 1099511628211ull;
    for (unsigned i = 0; i < t->clen; ++i)
        h = (h ^ t->comm[i]) * 1099511628211ull;
    return h | 1u;
}

static int
pf_thr_find(uint64_t key, int insert)
{
    unsigned i = (unsigned)((key * 0x9E3779B97F4A7C15ull) >> 40) % PF_THR_SLOTS;
    int dead = -1, empty = -1;

    for (unsigned n = 0; n < PF_THR_SLOTS; ++n) {
        uint64_t k = thr.slot[i].key;

        if (k == key)
            return (int)i;
        if (k == PF_THR_DEAD) {
            if (dead < 0)
                dead = (int)i;
        } else if (!k) {
            empty = (int)i;
            break;
        }
        if (++i == PF_THR_SLOTS)
            i = 0;
    }
    if (!insert)
        return -1;
    if (dead >= 0)
        i = (unsigned)dead;
    else if (empty >= 0 && thr.used < PF_THR_LIMIT) {
        i = (unsigned)empty;
        thr.used++;
    } else
        return -1;
    lkl_host_memset(&thr.slot[i], 0, sizeof(thr.slot[i]));
    thr.slot[i].key = key;
    return (int)i;
}

/* Start a window: pick full or delta and open a new plan/print token. */
static void
pf_thr_begin(uint64_t w)
{
    if (!++thr.token) {
        thr.token = 1;
        thr.synced = 0;
    }
    thr.full = !thr.synced || (thr.last_w && w != thr.last_w + 1) ||
               thr.age + 1 >= PF_THR_REFRESH;
    if (thr.full) {
        lkl_host_memset(thr.slot, 0, sizeof(thr.slot));
        thr.used = 0;
        thr.age = 0;
        thr.synced = 0;
    } else {
        thr.age++;
    }
}

static unsigned
pf_thr_entry_size(const struct pf_thr_entry *e)
{
    return pf_vlen(((uint64_t)e->t.gtid << 1) | (unsigned)e->del) + pf_vlen(e->t.btid) +
           pf_vlen(e->t.tgid) + pf_vlen(e->del ? 0 : e->t.clen) + (e->del ? 0 : e->t.clen);
}

/* The entry stream: changed tuples in source order, then deletions. Pass 1
 * (plan) and pass 2 (print) must yield the same stream. */
static int
pf_thr_next(pf_thr_src src, unsigned n, struct pf_thr_cursor *c, struct pf_thr_entry *e)
{
    while (c->i < n) {
        struct pf_thr_slot *s;
        uint32_t *mark;

        src(c->i++, &e->t);
        e->del = 0;
        e->hash = pf_thr_hash(&e->t);
        e->slot = pf_thr_find(pf_thr_key(&e->t), 1);
        if (e->slot < 0)
            return 1;
        s = &thr.slot[e->slot];
        mark = c->pass2 ? &s->sent : &s->seen;
        if (*mark == thr.token)
            continue;                   /* a repeat of this key in the window */
        *mark = thr.token;
        if (s->chash != e->hash)
            return 1;
    }
    while (c->tomb < PF_THR_SLOTS) {
        const struct pf_thr_slot *s = &thr.slot[c->tomb++];

        if (s->key && s->key != PF_THR_DEAD && s->chash && s->seen != thr.token) {
            e->del = 1;
            e->slot = (int)(s - thr.slot);
            e->t = (struct pf_thr_tuple){ .gtid = s->gtid, .btid = s->btid, .tgid = s->tgid };
            return 1;
        }
    }
    return 0;
}

/* Lines this window's table update needs, at least one. */
static unsigned
pf_thr_plan(pf_thr_src src, unsigned n)
{
    struct pf_thr_cursor c = { 0 };
    struct pf_thr_entry e;
    unsigned lines = 1, bytes = 0;

    while (pf_thr_next(src, n, &c, &e)) {
        unsigned size = pf_thr_entry_size(&e);

        if (bytes && bytes + size > PF_THR_RAW) {
            lines++;
            bytes = 0;
        }
        bytes += size;
    }
    return lines;
}

static void
pf_thr_commit(const struct pf_thr_entry *e)
{
    struct pf_thr_slot *s;

    if (e->slot < 0)
        return;
    s = &thr.slot[e->slot];
    if (e->del) {
        s->key = PF_THR_DEAD;
        s->chash = 0;
        return;
    }
    s->chash = e->hash;
    s->gtid = e->t.gtid;
    s->btid = e->t.btid;
    s->tgid = e->t.tgid;
}

/* Print `lines` (1..pf_thr_plan) lines; entries that do not fit stay unsent
 * and unrecorded. Returns 0 if a line could not be written; the next window
 * is then full. */
static int
pf_thr_emit(pf_thr_src src, unsigned n, unsigned lines, uint64_t w,
            pf_thr_write write, void *ctx)
{
    struct pf_thr_cursor c = { .pass2 = 1 };
    static struct pf_thr_entry staged[PF_THR_LINE_ENTRIES];
    struct pf_thr_entry cur;
    int have = pf_thr_next(src, n, &c, &cur);

    thr.synced = 0;
    for (unsigned part = 1; part <= lines; ++part) {
        unsigned char *p = dump.packed;
        unsigned count = 0, len;

        while (have && count < PF_THR_LINE_ENTRIES &&
               (unsigned)(p - dump.packed) + pf_thr_entry_size(&cur) <= PF_THR_RAW) {
            p = pf_put_varint(p, ((uint64_t)cur.t.gtid << 1) | (unsigned)cur.del);
            p = pf_put_varint(p, cur.t.btid);
            p = pf_put_varint(p, cur.t.tgid);
            p = pf_put_varint(p, cur.del ? 0 : cur.t.clen);
            if (!cur.del) {
                lkl_host_memcpy(p, cur.t.comm, cur.t.clen);
                p += cur.t.clen;
            }
            staged[count++] = cur;
            have = pf_thr_next(src, n, &c, &cur);
        }
        if (thr.full)
            len = (unsigned)host_snprintf(dump.line, sizeof(dump.line),
                    "\npf core thrb w=%llu full=1 p=%u/%u ", LU(w), part, lines);
        else
            len = (unsigned)host_snprintf(dump.line, sizeof(dump.line),
                    "\npf core thrb w=%llu base=%llu p=%u/%u ",
                    LU(w), LU(thr.last_w), part, lines);
        if (p == dump.packed)
            dump.line[len++] = '-';
        else
            len += pf_base64(dump.line + len, dump.packed, (unsigned)(p - dump.packed));
        dump.line[len++] = '\n';
        if (!write(ctx, len))
            return 0;
        for (unsigned i = 0; i < count; ++i)
            pf_thr_commit(&staged[i]);
    }
    thr.last_w = w;
    thr.synced = 1;
    return 1;
}

static int
pf_thr_src_dump(unsigned i, struct pf_thr_tuple *t)
{
    pf_tid_tuple(&dump.tids[dump.tid_order[i]], t);
    return 1;
}

static int
pf_thr_write_out(void *ctx, unsigned n)
{
    return pf_line_cost(ctx, n, 0);     /* real bytes */
}

/* A closed bank that the budget could not ship in PF_HOLD_MS is evicted so its
 * ring is free for the next window. Each row is counted under its own kind in
 * bank->overflow, which pf_dump reports in the window's drop list. */
static unsigned
pf_discard(struct pf_bank *bank, int cpu)
{
    struct pf_admission *admit = cpu ? &bank->cpu_records : &bank->records;
    unsigned *cursor = cpu ? &bank->cpu_consumed : &bank->consumed;
    const unsigned capacity = cpu ? PF_CPU_RESERVED : PF_EVENT_RECORDS;
    const unsigned offset = cpu ? PF_EVENT_RECORDS : 0;
    unsigned first = __atomic_load_n(cursor, __ATOMIC_RELAXED), count = 0;
    unsigned claimed = (unsigned)(__atomic_load_n(&admit->tickets, __ATOMIC_ACQUIRE) &
                                  PF_COUNT_MASK);

    while (first + count < claimed) {
        unsigned slot = offset + (first + count) % capacity;
        uint32_t kind;

        if (!__atomic_load_n(&bank->ready[slot], __ATOMIC_ACQUIRE))
            break;
        kind = bank->row[slot].kind;
        __atomic_fetch_add(&bank->overflow[kind < PF_KIND_LIMIT ? kind : 0], 1,
                           __ATOMIC_RELAXED);
        __atomic_store_n(&bank->ready[slot], 0, __ATOMIC_RELAXED);
        count++;
    }
    if (count)
        __atomic_store_n(cursor, first + count, __ATOMIC_RELEASE);
    return count;
}

/* The printer drains the fixed rings during the active window. Absolute
 * timestamps make a batch independent of writer completion order and of the
 * final window header, which arrives only after the coordinator closes it. */
static unsigned
pf_stream(struct pf_bank *bank, int cpu)
{
    struct pf_admission *admit = cpu ? &bank->cpu_records : &bank->records;
    unsigned *cursor = cpu ? &bank->cpu_consumed : &bank->consumed;
    const unsigned capacity = cpu ? PF_CPU_RESERVED : PF_EVENT_RECORDS;
    const unsigned offset = cpu ? PF_EVENT_RECORDS : 0;
    unsigned first = __atomic_load_n(cursor, __ATOMIC_RELAXED), count = 0;
    unsigned char *p = dump.packed;
    unsigned claimed = (unsigned)(__atomic_load_n(&admit->tickets, __ATOMIC_ACQUIRE) &
                                  PF_COUNT_MASK);

    if (pf_tokens() <= 0) {
        if (__atomic_load_n(&bank->phase, __ATOMIC_ACQUIRE) == PF_BANK_READY &&
            pf_tsc() - bank->ready_tsc > (uint64_t)PF_HOLD_MS * PF_TSC_KHZ)
            return pf_discard(bank, cpu);
        return 0;
    }
    while (first + count < claimed) {
        unsigned slot = offset + (first + count) % capacity;
        const struct lkl_pf_record *r = &bank->row[slot];
        unsigned size;

        if (!__atomic_load_n(&bank->ready[slot], __ATOMIC_ACQUIRE))
            break;
        size = pf_vlen(r->t0) + pf_vlen(r->t1 - r->t0) +
               pf_vlen(r->kind) + pf_vlen(r->tid) +
               pf_vlen(r->a) + pf_vlen(r->b) + pf_vlen(r->c);
        if ((unsigned)(p - dump.packed) + size > PF_PACK_RAW)
            break;
        p = pf_put_varint(p, r->t0);
        p = pf_put_varint(p, r->t1 - r->t0);
        p = pf_put_varint(p, r->kind);
        p = pf_put_varint(p, r->tid);
        p = pf_put_varint(p, r->a);
        p = pf_put_varint(p, r->b);
        p = pf_put_varint(p, r->c);
        if (!cpu && (r->kind == PF_ID_PC_ENTRY ||
                     r->kind == PF_ID_PC_TRAP ||
                     r->kind == PF_ID_PC) &&
            bank->cpu_pc_count < PF_MAX_LINES)
            bank->cpu_pc[bank->cpu_pc_count++] = *r;
        count++;
    }
    if (!count)
        return 0;
    unsigned n = (unsigned)host_snprintf(dump.line, sizeof(dump.line),
                                         "\npfb core w=%llu n=%u abs ",
                                         LU(bank->w), count);
    n += pf_base64(dump.line + n, dump.packed, (unsigned)(p - dump.packed));
    dump.line[n++] = '\n';
    lkl_host_pf_log_write(dump.line, (int)n);
    pf_spend(n);
    for (unsigned i = 0; i < count; ++i)
        __atomic_store_n(&bank->ready[offset + (first + i) % capacity], 0,
                         __ATOMIC_RELAXED);
    bank->streamed += count;
    __atomic_store_n(cursor, first + count, __ATOMIC_RELEASE);
    return count;
}


static int
pf_print_pack(struct pf_output *out, const unsigned *order, unsigned first, unsigned end)
{
    uint64_t last = dump.base;
    unsigned char *p = dump.packed;
    unsigned n;

    for (unsigned i = first; i < end; ++i) {
        const struct lkl_pf_record *r = pf_row_at(order[i]);

        p = pf_put_varint(p, r->t0 - last);
        p = pf_put_varint(p, r->t1 - r->t0);
        p = pf_put_varint(p, r->kind);
        p = pf_put_varint(p, r->tid);
        p = pf_put_varint(p, r->a);
        p = pf_put_varint(p, r->b);
        p = pf_put_varint(p, r->c);
        last = r->t0;
    }
    n = (unsigned)host_snprintf(dump.line, sizeof(dump.line),
            "\npfb core w=%llu n=%u ", LU(dump.w), end - first);
    n += pf_base64(dump.line + n, dump.packed, (unsigned)(p - dump.packed));
    dump.line[n++] = '\n';
    return pf_line(out, n);
}

static unsigned
pf_drop_chunk(char *dst, unsigned limit, unsigned *kind)
{
    unsigned bytes = 0;

    for (; *kind < PF_KIND_LIMIT; ++*kind) {
        char entry[24];
        unsigned len;

        if (!dump.drops[*kind])
            continue;
        len = (unsigned)host_snprintf(entry, sizeof(entry), "%s%u:%u",
                    bytes ? "," : "", *kind, dump.drops[*kind]);
        if (bytes + len > limit)
            break;
        if (dst)
            lkl_host_memcpy(dst + bytes, entry, len);
        bytes += len;
    }
    return bytes;
}

static unsigned
pf_drop_size(void)
{
    unsigned kind = 0, more = 0;

    (void)pf_drop_chunk(NULL, PF_DROP_FIRST, &kind);
    while (kind < PF_KIND_LIMIT) {
        (void)pf_drop_chunk(NULL, PF_DROP_NEXT, &kind);
        more++;
    }
    return more;
}

static int
pf_print_summary(struct pf_output *out, const struct pf_bank *bank, unsigned kept,
                 unsigned dropped, unsigned extra)
{
    unsigned kind = 0;
    uint64_t skipped = __atomic_exchange_n(&pf.skipped, 0, __ATOMIC_RELAXED);
    uint64_t tsc0 = bank->w * PF_PERIOD_TSC;
    unsigned n = (unsigned)host_snprintf(dump.line, sizeof(dump.line),
            "\npf core win w=%llu t0=%llu t1=%llu tsc0=%llu tsc1=%llu base=%llu recs=%u dropped=%u skipped=%llu sampler_overruns=%llu stretched=%llu stream=1 sampled=%u sampled_at=%llu thinned=%u drop=",
            LU(bank->w), LU(bank->start_ns), LU(bank->end_ns),
            LU(tsc0), LU(tsc0 + PF_WINDOW_TSC), LU(dump.base), kept, dropped, LU(skipped),
            LU(bank->sampler_overruns), LU(bank->sampler_stretched_ticks),
            PF_THIN_FACTOR, LU(bank->sampled_at),
            __atomic_load_n(&bank->thinned, __ATOMIC_RELAXED));

    n += pf_drop_chunk(dump.line + n, PF_DROP_FIRST, &kind);
    dump.line[n++] = '\n';
    if (!pf_line(out, n))
        return 0;
    while (extra-- && kind < PF_KIND_LIMIT) {
        n = (unsigned)host_snprintf(dump.line, sizeof(dump.line),
                    "\npf core drop w=%llu drop=", LU(dump.w));
        n += pf_drop_chunk(dump.line + n, PF_DROP_NEXT, &kind);
        dump.line[n++] = '\n';
        if (!pf_line(out, n))
            return 0;
    }
    return 1;
}

static unsigned
pf_collect(struct pf_bank *bank)
{
    lkl_host_memset(dump.base_drops, 0, sizeof(dump.base_drops));
    for (unsigned i = 0; i < PF_KIND_LIMIT; ++i)
        dump.base_drops[i] = __atomic_load_n(&bank->overflow[i], __ATOMIC_RELAXED);
    return 0;
}

static void
pf_cpu_capture(struct pf_bank *bank, int ending)
{
    unsigned n;
    const uint64_t before = lkl_pf_now_ns();

    if (!ending)
        lkl_host_memset(bank->cpu_start, 0, sizeof(bank->cpu_start));
    n = lkl_proc_snapshot_tasks_ex(cpu_snapshot, PF_TASKS, LKL_SNAP_F_NO_RESIDENT, cpu_snapshot_at, pf_snapshot_now);
    const uint64_t after = lkl_pf_now_ns();
    const uint64_t midpoint = before + (after - before) / 2;
    if (ending) {
        bank->cpu_end_ns = midpoint;
        bank->cpu_end_total = n;
    } else {
        bank->cpu_start_ns = midpoint;
        bank->cpu_start_total = n;
    }
    if (n > PF_TASKS)
        n = PF_TASKS;
    if (ending)
        bank->cpu_end_count = 0;
    for (unsigned i = 0; i < n; ++i) {
        const struct lkl_snap_task *task = &cpu_snapshot[i];
        if (!task->bsd_tid)
            continue;
        const uint64_t ns = task->utime_ns + task->stime_ns;
        const uint64_t at = cpu_snapshot_at[i];     /* when this thread's CPU time was read, not the snapshot midpoint */
        if (ending) {
            bank->cpu_end[bank->cpu_end_count++] =
                (struct pf_cpu_stamp){ .ns = ns, .at = at, .tid = task->bsd_tid };
        } else {
            unsigned slot = (task->bsd_tid * 2654435761u) & (2 * PF_TASKS - 1);
            while (bank->cpu_start[slot].tid &&
                   bank->cpu_start[slot].tid != task->bsd_tid)
                slot = (slot + 1) & (2 * PF_TASKS - 1);
            bank->cpu_start[slot] =
                (struct pf_cpu_stamp){ .ns = ns, .at = at, .tid = task->bsd_tid };
        }
    }
}

/* Sample the core's state gauges.  `vit` is private to the caller's thread (the coordinator or the hb thread). */
static void
pf_gauge_sample(struct ps5_vitals *vit, struct ps5_gauge *g)
{
    ps5_vitals_snapshot(vit);
    ps5_gauge_from_vitals(g, vit);
}

/* The window-close INFRA_GAUGE rows (one per gauge set), emitted with the closed-window rows of the printer. */
static void
pf_gauge_closed(struct pf_bank *bank)
{
    if (!bank->gauge_close_ok)
        return;
    for (unsigned set = 0; set < PS5_GAUGE_SETS; ++set) {
        unsigned long long a, b, c;

        ps5_gauge_pack(&bank->gauge_close, set, PS5_GAUGE_CLOSE, bank->w, &a, &b, &c);
        lkl_pf_closed_rec(PF_ID_INFRA_GAUGE, 0, bank->gauge_close_ns, bank->gauge_close_ns, a, b, c);
    }
}

static void
pf_cpu_closed(struct pf_bank *bank)
{
    lkl_pf_closed_rec(PF_ID_THR_CPU_COVERAGE, 0, bank->cpu_start_ns,
                      bank->cpu_end_ns, bank->cpu_start_total, bank->cpu_end_total,
                      ((uint64_t)(bank->cpu_start_total > PF_TASKS ?
                                  bank->cpu_start_total - PF_TASKS : 0) << 32) |
                      (bank->cpu_end_total > PF_TASKS ?
                       bank->cpu_end_total - PF_TASKS : 0));
    for (unsigned i = 0; i < bank->cpu_end_count; ++i) {
        const struct pf_cpu_stamp *end = &bank->cpu_end[i];
        unsigned slot = (end->tid * 2654435761u) & (2 * PF_TASKS - 1);
        while (bank->cpu_start[slot].tid &&
               bank->cpu_start[slot].tid != end->tid)
            slot = (slot + 1) & (2 * PF_TASKS - 1);
        const struct pf_cpu_stamp *start = &bank->cpu_start[slot];
        const uint64_t delta = start->tid && end->ns >= start->ns ?
            end->ns - start->ns : UINT64_MAX;
        lkl_pf_closed_rec(PF_ID_THR_CPU, end->tid, start->tid ? start->at : bank->cpu_start_ns,
                          end->at, LKL_PF_ROLE_GUEST_ENDPOINT, delta, end->ns);
    }
}

static void
pf_dump(struct pf_bank *bank, struct pf_output *out)
{
    unsigned path_len[PF_PATHS], path_parts[PF_PATHS];
    unsigned nrows, path_end, nthr, thr_need, nprint, nlines, extra = 0, dropped;
    const unsigned budget = PF_MAX_LINES;
    uint64_t t0 = bank->start_ns;
    const unsigned *order, *print_order = NULL;

    if (!pf_wait_inactive())
        return;

    dump.bank = bank;
    dump.w = bank->w;
    dump.n = 0;
    nrows = pf_collect(bank);
    dump.path_safe = __atomic_load_n(&bank->paths.finished, __ATOMIC_ACQUIRE) == bank->path_total;
    if (__atomic_load_n(&pf.stop, __ATOMIC_ACQUIRE))
        return;
    if (lkl_pf_core_enabled(LKL_PF_CORE_REC))
        pf_gauge_closed(bank);
    if (lkl_pf_core_enabled(LKL_PF_CORE_PROF))
        pf_cpu_closed(bank);
    if (lkl_pf_core_enabled(LKL_PF_CORE_PROF))
        lkl_pf_cpu_closed(bank->w, bank->cpu_pc, bank->cpu_pc_count, &pf.stop);
    for (unsigned i = 0; i < dump.n; ++i)
        dump.order[0][nrows++] = PF_RECORDS + i;
    order = pf_sort(nrows, t0);
    if (!order || __atomic_load_n(&pf.stop, __ATOMIC_ACQUIRE))
        return;
    pf_thread_snapshot(order, nrows);
    pf_thr_begin(bank->w);
    thr_need = pf_thr_plan(pf_thr_src_dump, dump.ntids);
    unsigned protected_count = 0;
    for (unsigned i = 0; i < nrows; ++i)
        protected_count += pf_cpu_record(pf_row_at(order[i]));
    unsigned *selected = order == dump.order[0] ? dump.order[1] : dump.order[0];
    if (__atomic_load_n(&pf.stop, __ATOMIC_ACQUIRE))
        return;
    for (unsigned i = 0; i < PF_PATHS; ++i) {
        unsigned len = __atomic_load_n(&bank->path[i].len, __ATOMIC_ACQUIRE);

        path_len[i] = len ? len - 1 : 0;
        path_parts[i] = len ? pf_path_parts(&bank->path[i], len - 1) : 0;
    }

    /* Bound the total lines, including all metadata. Count records before
     * printing the summary, then write each pack once. */
    for (;;) {
        unsigned room = budget - 2 - extra, more;
        /* At most ten bytes per varint and seven varints per record. Keep
         * up to a quarter of the budget for data even in metadata-heavy
         * windows, but don't reserve more lines than the data can use. */
        const unsigned max_rows_per_line = PF_PACK_RAW / (7u * 10u);
        unsigned reserve = (nrows + max_rows_per_line - 1) / max_rows_per_line;
        unsigned metadata;

        if (reserve > (room + 3) / 4)
            reserve = (room + 3) / 4;
        unsigned cpu_lines = (protected_count * 80u + PF_PACK_RAW - 81u) /
            (PF_PACK_RAW - 80u);
        if (reserve < cpu_lines)
            reserve = cpu_lines < room ? cpu_lines : room;
        metadata = room - reserve;
        for (path_end = 0; path_end < PF_PATHS && path_parts[path_end] <= metadata; ++path_end)
            metadata -= path_parts[path_end];
        nthr = thr_need < metadata ? thr_need : metadata;
        unsigned lines = metadata - nthr + reserve;
        lkl_host_memcpy(dump.drops, dump.base_drops, sizeof(dump.drops));
        unsigned kept = pf_partition(order, nrows, selected, lines, protected_count);
        if (__atomic_load_n(&pf.stop, __ATOMIC_ACQUIRE))
            return;
        print_order = selected;
        nprint = pf_pack_plan(print_order, kept, lines, &nlines);
        for (unsigned i = nprint; i < kept; ++i) {
            unsigned kind = pf_row_at(print_order[i])->kind;

            dump.drops[kind < PF_KIND_LIMIT ? kind : 0]++;
            if ((i & 4095u) == 4095u && !pf_wait(1))
                return;
        }
        more = pf_drop_size();
        if (more <= extra || extra == budget - 2)
            break;
        extra = more < budget - 2 ? more : budget - 2;
    }
    dropped = 0;
    for (unsigned i = 0; i < PF_KIND_LIMIT; ++i)
        dropped += dump.drops[i];
    if (!pf_print_summary(out, bank, nprint + bank->streamed, dropped, extra) ||
        !pf_print(out, "pf core clock w=%llu host_ns=%llu tsc=%llu guest_mono_ns=%llu guest_real_ns=%llu\n",
                  LU(bank->w), LU(bank->clock_host_ns), LU(bank->clock_tsc), bank->clocks[0], bank->clocks[1]))
        return;
    if (nthr && !pf_thr_emit(pf_thr_src_dump, dump.ntids, nthr, bank->w, pf_thr_write_out, out))
        return;
    for (unsigned i = 0; i < path_end; ++i)
        if (path_parts[i] && !pf_print_path(out, &bank->path[i], path_len[i], path_parts[i]))
            return;
    for (unsigned i = 0, first = 0; i < nlines; ++i) {
        if (!pf_print_pack(out, print_order, first, dump.line_end[i]))
            return;
        first = dump.line_end[i];
    }
}

static void
pf_open(struct pf_bank *bank, uint64_t w)
{
    uint64_t t0 = pf_tsc(), ns = lkl_pf_now_ns(), t1 = pf_tsc();
    uint64_t mid = t0 + (t1 - t0) / 2;
    uint64_t start = w * PF_PERIOD_TSC;
    uint64_t mult = __atomic_load_n(&pf.ns_mult_q32, __ATOMIC_RELAXED);
    uint64_t bias = ns - pf_scale_ns(mid, mult);

    /* Use the same scale in both directions. Re-anchor to native
     * nanouptime between windows without moving the raw TSC grid. */
    __atomic_store_n(&pf.ns_bias, bias, __ATOMIC_RELAXED);
    bank->start_ns = pf_scale_ns(start, mult) + bias;
    bank->end_ns = pf_scale_ns(start + PF_WINDOW_TSC, mult) + bias;
    lkl_host_memset(bank->ready, 0, sizeof(bank->ready));
    lkl_host_memset(bank->overflow, 0, sizeof(bank->overflow));
    __atomic_store_n(&bank->sampled_at, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&bank->thinned, 0, __ATOMIC_RELAXED);
    bank->consumed = bank->cpu_consumed = bank->streamed = bank->cpu_pc_count = 0;
    bank->gauge_close_ok = 0;
    for (unsigned i = 0; i < PF_PATHS; ++i) {
        bank->path[i].hash = 0;
        bank->path[i].len = 0;
    }
    bank->w = w;
    bank->prefix = 0;
    __atomic_store_n(&bank->phase, PF_BANK_OPEN, __ATOMIC_RELAXED);
    __atomic_store_n(&bank->records.finished, 0, __ATOMIC_RELAXED);
    bank->cpu_prefix = 0;
    __atomic_store_n(&bank->paths.finished, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&bank->paths.tickets, PF_EPOCH(w), __ATOMIC_RELEASE);
    __atomic_store_n(&bank->cpu_records.finished, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&bank->records.tickets, PF_EPOCH(w), __ATOMIC_RELEASE);
    __atomic_store_n(&bank->cpu_records.tickets, PF_EPOCH(w), __ATOMIC_RELEASE);
    __atomic_store_n(&pf.armed_start_plus1, start + 1, __ATOMIC_RELEASE);
}

static unsigned
pf_seal(struct pf_admission *a)
{
    return (unsigned)(__atomic_fetch_or(&a->tickets, PF_CLOSED, __ATOMIC_ACQ_REL) & PF_COUNT_MASK);
}

static void
pf_signal_printer(void)
{
    __atomic_fetch_add(&pf.wake, 1, __ATOMIC_RELEASE);
    lkl_host_wake(&pf.wake);
}

static void
pf_close(struct pf_bank *bank)
{
    uint64_t h0, h1, tsc0, tsc1;

    __atomic_store_n(&pf.armed_start_plus1, 0, __ATOMIC_RELEASE);
    bank->total = pf_seal(&bank->records);
    bank->cpu_total = pf_seal(&bank->cpu_records);
    bank->path_total = pf_seal(&bank->paths);
    h0 = lkl_pf_now_ns();
    tsc0 = pf_tsc();
    lkl_pf_guest_clocks(bank->clocks);
    tsc1 = pf_tsc();
    h1 = lkl_pf_now_ns();
    bank->clock_host_ns = h0 + (h1 - h0) / 2;
    bank->clock_tsc = tsc0 + (tsc1 - tsc0) / 2;
    bank->sampler_overruns = lkl_pf_sampler_overruns();
    bank->sampler_stretched_ticks = lkl_pf_sampler_stretched_ticks();
    bank->ready_tsc = pf_tsc();
    __atomic_store_n(&bank->phase, PF_BANK_READY, __ATOMIC_RELEASE);
    pf_signal_printer();
}

static int
pf_drained(struct pf_bank *bank)
{
    unsigned total = bank->total, cpu_total = bank->cpu_total;
    return __atomic_load_n(&bank->consumed, __ATOMIC_ACQUIRE) == total &&
        __atomic_load_n(&bank->cpu_consumed, __ATOMIC_ACQUIRE) == cpu_total &&
        __atomic_load_n(&bank->paths.finished, __ATOMIC_ACQUIRE) == bank->path_total;
}

static int
pf_bank_available(struct pf_bank *bank, uint64_t start)
{
    unsigned phase = __atomic_load_n(&bank->phase, __ATOMIC_ACQUIRE);

    return phase == PF_BANK_FREE ||
        (phase == PF_BANK_PRINTED && bank->released_tsc <= start && pf_drained(bank));
}

static int
pf_wait_until(uint64_t until)
{
    uint64_t now;

    while ((now = pf_tsc()) < until) {
        uint64_t ms = (until - now + PF_TSC_KHZ - 1) / PF_TSC_KHZ;

        if (!pf_wait(ms < 1000 ? (unsigned)ms : 1000))
            return 0;
    }
    return !__atomic_load_n(&pf.stop, __ATOMIC_ACQUIRE);
}

static void
pf_coordinator(void *unused)
{
    uint64_t now, w;

    if (!ps5_pf_priority("coordinator", 767))
        return;
    while (lkl_ld32(&lkl_keep.state) == LKL_STATE_BOOTING)
        if (!pf_wait(1))
            return;
    pf_init_clock();
    now = pf_tsc();
    w = now / PF_PERIOD_TSC + (now % PF_PERIOD_TSC >= PF_WINDOW_TSC);
    while (pf_running()) {
        lkl_pf_thread_cpu_tick(LKL_PF_NATIVE_COORDINATOR);
        struct pf_bank *bank;
        uint64_t actual = pf_tsc() / PF_PERIOD_TSC, start, end;

        if (actual > w) {
            __atomic_fetch_add(&pf.skipped, actual - w, __ATOMIC_RELAXED);
            w = actual;
        }
        start = w * PF_PERIOD_TSC;
        end = start + PF_WINDOW_TSC;
        bank = pf_bank_for(w);
        /* Pre-arm if possible. Otherwise recheck at the boundary, but
         * never let a late printer release turn a skip into a partial lap. */
        if (!pf_bank_available(bank, start) && !pf_wait_until(start))
            return;
        if (!pf_bank_available(bank, start) || pf_tsc() >= end) {
            __atomic_fetch_add(&pf.skipped, 1, __ATOMIC_RELAXED);
            ++w;
            if (!pf_wait(1))
                return;
            continue;
        }
        pf_open(bank, w);
        lkl_pf_hb_coord(1);
        if (!pf_wait_until(start) || !pf_running())
            return;
        lkl_pf_hb_coord(2);
        lkl_pf_thread_cpu_tick(LKL_PF_NATIVE_COORDINATOR);
        now = pf_tsc();
        if (lkl_pf_core_enabled(LKL_PF_CORE_PROF))
            pf_cpu_capture(bank, 0);
        lkl_pf_hb_coord(3);
        if (lkl_pf_core_enabled(LKL_PF_CORE_REC)) {
            if (now < end) {
                lkl_pf_mem_window(lkl_pf_btid());
                static struct ps5_vitals vit;
                struct ps5_gauge g;
                const uint64_t gns = lkl_pf_now_ns();

                pf_gauge_sample(&vit, &g);
                for (unsigned set = 0; set < PS5_GAUGE_SETS; ++set) {
                    unsigned long long a, b, c;

                    ps5_gauge_pack(&g, set, PS5_GAUGE_OPEN, w, &a, &b, &c);
                    lkl_pf_rec(PF_ID_INFRA_GAUGE, 0, gns, gns, a, b, c);
                }
            } else
                __atomic_fetch_add(&pf_mem_window_skipped, 1, __ATOMIC_RELAXED);
        }
        lkl_pf_hb_coord(4);
        if (!pf_wait_until(end) || !pf_running())
            return;
        lkl_pf_hb_coord(5);
        if (lkl_pf_core_enabled(LKL_PF_CORE_REC)) {
            static struct ps5_vitals vit;

            pf_gauge_sample(&vit, &bank->gauge_close);
            bank->gauge_close_ns = lkl_pf_now_ns();
            __atomic_store_n(&bank->gauge_close_ok, 1, __ATOMIC_RELEASE);
        }
        if (lkl_pf_core_enabled(LKL_PF_CORE_PROF))
            pf_cpu_capture(bank, 1);
        lkl_pf_hb_coord(6);
        pf_close(bank);
        lkl_pf_hb_coord(7);
        ++w;
    }
}

/* ---- window-boundary heartbeat (diagnostic) --------------------------------------------------------------------
 * Deaths of PRT/BL4 sessions cluster in the first milliseconds of a pf window (profile of collect-pf95b b1/b2/b4).  This thread writes one
 * `pf core hb` line per millisecond from 2 ms before a window opens to 30 ms after it (every 10 ms from 100 ms before to 145 ms after), straight into
 * the PF log ring, carrying
 *   cs=<coordinator step>/<steps>   where pf_coordinator is (1 armed, 2 woke, 3 task snapshot done, 4 mem window done, 5 window end, 6 end snapshot, 7 closed)
 *   ss=<ticks>/<stage>/<idx>/<n>/<age us>  the sampler: scans finished, current stage (0 idle, 1 per-CPU runstate, 2 endpoint copy, 3 tdfind, 4 proc
 *      locked, 5 scan done), endpoint index/count, and how long the current tdfind has run;  t=<tid of the endpoint thread being looked up>
 *   sp/pm/bm/th/am/ao/at/gb   ps5_ampr_diag_hb: the looked-up thread's process mutex, the BigApp proc mutex, tidhash_lock, the A53MM mutex and its
 *      owner pid, the A53MM wait TSC word, the gbase VM lock, each with the owner thread (tid.td_state.oncpu)
 * The frontend drains the PF ring every millisecond around a window (common/ps5log/pf.c hb poll), so the last lines before a stop reach the collector.
 * Read-only, takes no lock, never touches the lease or a fault path.  Runs while the coordinator runs (pf=core_coord). */
#define PF_HB_PRE_MS 100u
#define PF_HB_FAST_BEFORE_MS 2u
#define PF_HB_FAST_AFTER_MS 30u
#define PF_HB_TAIL_MS 20u
#define PF_HB_SLOW_MS 10u
/* Between windows (pf104 died 2.6 s after a window closed: the heartbeat had been silent for 2.5 s) the thread keeps one `pf core hb` line every
 * PF_HB_IDLE_MS and one `pf core vit` line (ps5_vitals.c: cumulative block I/O, host socket, syscall/fault, mapper, PT pool, GPU and sound counters)
 * every PF_VIT_MS, so the last words before a stop are never older than that.  The frontend's gasp thread forwards both lines by UDP as soon as it
 * reads them (common/ps5log gasp channel), which does not queue behind the window dump on the TCP stream. */
#define PF_HB_IDLE_MS 50u
#define PF_VIT_MS 100u

static struct {
    uint64_t coord_n, ticks, enter_tsc, td, seq;
    unsigned coord_step, stage, idx, n, tid;
} hb;

void
lkl_pf_hb_coord(unsigned step)
{
    __atomic_store_n(&hb.coord_step, step, __ATOMIC_RELAXED);
    __atomic_fetch_add(&hb.coord_n, 1, __ATOMIC_RELAXED);
}

void
lkl_pf_hb_samp(unsigned stage, unsigned idx, unsigned n, const void *td, unsigned tid)
{
    if (stage == 3)
        __atomic_store_n(&hb.enter_tsc, pf_tsc(), __ATOMIC_RELAXED);
    else if (stage == 5)
        __atomic_fetch_add(&hb.ticks, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&hb.td, (uint64_t)(unsigned long)td, __ATOMIC_RELAXED);
    __atomic_store_n(&hb.tid, tid, __ATOMIC_RELAXED);
    __atomic_store_n(&hb.idx, idx, __ATOMIC_RELAXED);
    __atomic_store_n(&hb.n, n, __ATOMIC_RELAXED);
    __atomic_store_n(&hb.stage, stage, __ATOMIC_RELEASE);
}

/* The pf subsystem bits as the `pfm=` field of every hb line (REC 1, PROF 2, COORD 4, HOSTWAIT 8, GASP 16). */
static unsigned
pf_core_bits(void)
{
    return (lkl_pf_core_enabled(LKL_PF_CORE_REC) ? 1u : 0) | (lkl_pf_core_enabled(LKL_PF_CORE_PROF) ? 2u : 0) |
        (lkl_pf_core_enabled(LKL_PF_CORE_COORD) ? 4u : 0) | (lkl_pf_core_enabled(LKL_PF_CORE_HOSTWAIT) ? 8u : 0) |
        (lkl_pf_core_enabled(LKL_PF_CORE_GASP) ? 16u : 0);
}

static void
pf_hb_emit(uint64_t w, int64_t off_us, uint64_t now)
{
    char line[480];
    struct lkl_proc_pf_sample_stats ss;
    unsigned stage = __atomic_load_n(&hb.stage, __ATOMIC_ACQUIRE);
    uint64_t td = __atomic_load_n(&hb.td, __ATOMIC_RELAXED);
    uint64_t enter = __atomic_load_n(&hb.enter_tsc, __ATOMIC_RELAXED);
    unsigned mask = pf_core_bits();
    int n;
    static struct ps5_vitals vit;
    struct ps5_gauge g;

    lkl_proc_pf_sample_stats(&ss);
    pf_gauge_sample(&vit, &g);
    n = host_snprintf(line, sizeof(line),
                          "\npf core hb w=%llu o=%lld k=%llu pfm=%x cs=%u/%llu ss=%llu/%u/%u/%u/%llu t=%u tsc=%llu sc=%u/%u/%u/%u mw=%llu",
                          LU(w), (long long)off_us, LU(__atomic_fetch_add(&hb.seq, 1, __ATOMIC_RELAXED)), mask,
                          __atomic_load_n(&hb.coord_step, __ATOMIC_RELAXED), LU(__atomic_load_n(&hb.coord_n, __ATOMIC_RELAXED)),
                          LU(__atomic_load_n(&hb.ticks, __ATOMIC_RELAXED)), stage, __atomic_load_n(&hb.idx, __ATOMIC_RELAXED),
                          __atomic_load_n(&hb.n, __ATOMIC_RELAXED),
                          LU(stage == 3 && now > enter ? (now - enter) / (PF_TSC_KHZ / 1000) : 0),
                          __atomic_load_n(&hb.tid, __ATOMIC_RELAXED), LU(now),
                          ss.cursor, ss.total, ss.over_probe_max, ss.laps, LU(__atomic_load_n(&pf_mem_window_skipped, __ATOMIC_RELAXED)));

    if (n <= 0 || (unsigned)n >= sizeof(line) - 2)
        return;
    n += ps5_gauge_format(line + n, sizeof(line) - 2 - (unsigned)n, &g);
    n += ps5_ampr_diag_hb(line + n, sizeof(line) - 2 - (unsigned)n, stage == 3 || stage == 4 ? td : 0);
    if (ps5_risk_format)
        n += ps5_risk_format(line + n, sizeof(line) - 2 - (unsigned)n, now, PF_TSC_KHZ / 1000);
    line[n++] = '\n';
    lkl_host_pf_log_write(line, n);
}

/* The same line when no coordinator runs (pf=gasp without core_coord): no window, bank, coordinator step or sampler fields, which only the coordinator and the task
 * sampler maintain.  `w=0 o=0` and `nowin=1` keep the line parseable by the readers that key on `k`, `w`, `o`; the gauges and the lock owners are the same. */
static void
pf_hb_emit_nowin(uint64_t now)
{
    char line[320];
    int n;
    static struct ps5_vitals vit;
    struct ps5_gauge g;

    pf_gauge_sample(&vit, &g);
    n = host_snprintf(line, sizeof(line), "\npf core hb w=0 o=0 k=%llu pfm=%x nowin=1 tsc=%llu",
                      LU(__atomic_fetch_add(&hb.seq, 1, __ATOMIC_RELAXED)), pf_core_bits(), LU(now));
    if (n <= 0 || (unsigned)n >= sizeof(line) - 2)
        return;
    n += ps5_gauge_format(line + n, sizeof(line) - 2 - (unsigned)n, &g);
    n += ps5_ampr_diag_hb(line + n, sizeof(line) - 2 - (unsigned)n, 0);
    if (ps5_risk_format)
        n += ps5_risk_format(line + n, sizeof(line) - 2 - (unsigned)n, now, PF_TSC_KHZ / 1000);
    line[n++] = '\n';
    lkl_host_pf_log_write(line, n);
}

/* One `pf core vit` line when PF_VIT_MS have passed since the last one.  Only the hb thread calls this (the statics are its own). */
static void
pf_vit_emit(uint64_t now)
{
    static struct ps5_vitals vit;
    static uint64_t last, seq;
    char line[512];
    int n;

    if (last && now - last < PF_VIT_MS * (uint64_t)PF_TSC_KHZ)
        return;
    ps5_vitals_snapshot(&vit);
    n = ps5_vitals_format(line, sizeof(line), &vit, seq++, now, last && now > last ? (now - last) / (PF_TSC_KHZ / 1000) : 0);
    last = now;
    if (n > 0)
        lkl_host_pf_log_write(line, n);
}

/* Crash detector (ps5_diag/ps5_panicdiag.c): the heartbeat thread, which needs neither the guest nor the lease, watches panicstr, the dump-owner word and Sony's crash
 * record, and writes `pf core crash` lines into the PF ring while any shows a crash.  The frontend's gasp thread reads the ring every 5 ms and sends them by UDP, so the
 * registers and panic text of a fatal trap, a double fault (which never sets panicstr) or a panic reach the PC even when the guest-timer reader cannot run.  Weak: builds
 * and host tests without the diagnostic have no detector. */
#define PF_CRASH_MS 20u
extern unsigned ps5_panicdiag_crash_report(void (*sink)(const char *s, int n)) __attribute__((weak));

static void
pf_crash_sink(const char *s, int n)
{
    lkl_host_pf_log_write(s, n);
}

static unsigned
pf_crash_check(void)
{
    return ps5_panicdiag_crash_report ? ps5_panicdiag_crash_report(pf_crash_sink) : 0;
}

/* GPU line (ps5_diag/ps5_gpuhang.c, firmware 10.60 only): samples the CP/GRBM/GCVM registers and the gc driver's ring-ownership, reset and fault bookkeeping and writes a `pf core gc` line into the PF ring
 * when something changed (at least every second while the GPU is busy, every 100 ms while it is stalled).  The one-shot capture it replaces as the trigger ran from the guest's timer programming and never
 * fired in six GPU stalls (collect-pf95b).  It has a thread of its own (pf_gc) because the heartbeat thread only exists with a pf layer on, and the line is wanted without one (collect-pf95b, pf112: no gc line
 * in the whole session).  Weak like the crash detector; the function rate-limits itself (a sample per 250 ms, per 100 ms while stalled), so calling it every 100 ms costs a clock read. */
extern unsigned ps5_gpuhang_report(void (*sink)(const char *s, int n)) __attribute__((weak));

static void
pf_gpu_check(void)
{
    if (ps5_gpuhang_report)
        (void)ps5_gpuhang_report(pf_crash_sink);
}

#define PF_GC_POLL_MS 100u

static void
pf_gc(void *unused)
{
    (void)unused;
    if (!ps5_pf_priority("gc", 767))
        return;
    while (lkl_ld32(&lkl_keep.state) == LKL_STATE_BOOTING) {
        if (!pf_wait(10))
            return;
    }
    while (pf_running()) {
        pf_gpu_check();
        if (!pf.hb)
            (void)pf_crash_check();             /* the crash detector rides the heartbeat thread, which a run with every pf layer off does not have */
        if (!pf_wait(PF_GC_POLL_MS))
            return;
    }
}

static void
pf_hb(void *unused)
{
    const uint64_t khz = PF_TSC_KHZ;

    (void)unused;
    const int windowed = pf.coordinator != 0;       /* pf=gasp alone starts this thread with no coordinator and no window */
    if (!ps5_pf_priority("hb", 767))
        return;
    while (lkl_ld32(&lkl_keep.state) == LKL_STATE_BOOTING) {
        (void)pf_crash_check();
        if (!pf_wait(1))
            return;
    }
    while (pf_running() && !windowed) {
        const uint64_t now = pf_tsc();
        unsigned wait = PF_HB_IDLE_MS;

        pf_hb_emit_nowin(now);
        pf_vit_emit(now);
        if (pf_crash_check() && wait > PF_CRASH_MS)
            wait = PF_CRASH_MS;
        if (!pf_wait(wait))
            return;
    }
    while (pf_running()) {
        const uint64_t now = pf_tsc(), phase = now % PF_PERIOD_TSC, remain = PF_PERIOD_TSC - phase;
        unsigned wait;

        if (phase < PF_WINDOW_TSC + PF_HB_TAIL_MS * khz) {
            const unsigned ms = (unsigned)(phase / khz);

            pf_hb_emit(now / PF_PERIOD_TSC, (int64_t)(phase / (khz / 1000)), now);
            wait = ms < PF_HB_FAST_AFTER_MS ? 1 : PF_HB_SLOW_MS;
        } else if (remain <= PF_HB_PRE_MS * khz) {
            const unsigned ms = (unsigned)(remain / khz);

            pf_hb_emit(now / PF_PERIOD_TSC + 1, -(int64_t)(remain / (khz / 1000)), now);
            wait = ms > PF_HB_SLOW_MS + PF_HB_FAST_BEFORE_MS ? PF_HB_SLOW_MS :
                ms > PF_HB_FAST_BEFORE_MS ? ms - PF_HB_FAST_BEFORE_MS : 1;
        } else {
            const uint64_t ms = (remain - PF_HB_PRE_MS * khz) / khz;

            pf_hb_emit(now / PF_PERIOD_TSC + 1, -(int64_t)(remain / (khz / 1000)), now);
            wait = ms < PF_HB_IDLE_MS ? (unsigned)(ms ? ms : 1) : PF_HB_IDLE_MS;
        }
        pf_vit_emit(now);
        if (pf_crash_check() && wait > PF_CRASH_MS)
            wait = PF_CRASH_MS;
        if (!pf_wait(wait))
            return;
    }
}

static void
pf_printer(void *unused)
{
    struct pf_output out;

    (void)unused;
    lkl_host_memset(&out, 0, sizeof(out));
    if (!ps5_pf_priority("printer", 767))
        return;
    while (!__atomic_load_n(&pf.stop, __ATOMIC_ACQUIRE)) {
        lkl_pf_thread_cpu_tick(LKL_PF_NATIVE_PRINTER);
        unsigned wake = __atomic_load_n(&pf.wake, __ATOMIC_ACQUIRE);
        struct pf_bank *next = NULL;
        unsigned streamed = 0;

        for (unsigned i = 0; i < PF_BANKS; ++i) {
            struct pf_bank *bank = &pf.bank[i];
            unsigned phase = __atomic_load_n(&bank->phase, __ATOMIC_ACQUIRE);
            if (phase == PF_BANK_OPEN || phase == PF_BANK_READY) {
                streamed += pf_stream(bank, 0);
                streamed += pf_stream(bank, 1);
            }
            if (phase == PF_BANK_READY && pf_drained(bank) &&
                (!next || bank->w < next->w))
                next = bank;
        }
        if (next) {
            __atomic_store_n(&next->phase, PF_BANK_DRAINING, __ATOMIC_RELAXED);
            pf_dump(next, &out);
            next->released_tsc = pf_tsc();
            __atomic_store_n(&next->phase, PF_BANK_PRINTED, __ATOMIC_RELEASE);
        } else if (!streamed && lkl_host_wait_ms(&pf.wake, wake, 1) == 1) {
            return;
        }
    }
}

int
lkl_pf_quiesce(void)
{
    if (!pf.allocation && !pf.hb && !pf.gc)
        return 0;
    __atomic_store_n(&pf.stop, 1, __ATOMIC_RELEASE);
    lkl_host_wake(&pf.stop);
    pf_signal_printer();
    if (pf.coordinator) {
        if (lkl_host_thread_join_bounded(pf.coordinator, 100) != 0)
            return LKL_EBUSY;
        pf.coordinator = 0;
    }
    if (pf.hb) {
        if (lkl_host_thread_join_bounded(pf.hb, 100) != 0)
            return LKL_EBUSY;
        pf.hb = 0;
    }
    if (pf.gc) {
        if (lkl_host_thread_join_bounded(pf.gc, 100) != 0)
            return LKL_EBUSY;
        pf.gc = 0;
    }
    __atomic_store_n(&pf.armed_start_plus1, 0, __ATOMIC_RELEASE);
    if (pf.printer) {
        if (lkl_host_thread_join_bounded(pf.printer, 100) != 0)
            return LKL_EBUSY;
        pf.printer = 0;
    }
    return 0;
}

static void
pf_abandon_record(struct pf_bank *bank, unsigned slot)
{
    uint32_t kind = bank->row[slot].kind;
    char line[96];
    int n;

    if (kind >= PF_KIND_LIMIT)
        kind = 0;
    __atomic_fetch_add(&bank->overflow[kind], 1, __ATOMIC_RELAXED);
    n = host_snprintf(line, sizeof(line), "\npf core drop w=%llu drop=%u:1\n",
                      LU(bank->w), kind);
    if (n > 0 && (unsigned)n < sizeof(line))
        lkl_host_pf_log_write(line, n);
}

int
lkl_pf_stop(void)
{
    if (!pf.allocation)
        return pf.hb || pf.gc ? lkl_pf_quiesce() : 0;  /* pf=gasp without windows: only the hb and gc threads exist */
    if (lkl_pf_quiesce() != 0)
        return LKL_EBUSY;
    /* DEAD can unwind before the coordinator's seal. Free only after the
     * join and after all producer reservations in both banks retire. */
    for (unsigned i = 0; i < PF_BANKS; ++i) {
        struct pf_bank *bank = &pf.bank[i];

        bank->total = pf_seal(&bank->records);
        bank->cpu_total = pf_seal(&bank->cpu_records);
        bank->path_total = pf_seal(&bank->paths);
    }
    for (unsigned i = 0; i < PF_BANKS; ++i) {
        struct pf_bank *bank = &pf.bank[i];
        /* A stopped printer cannot consume a reservation that raced with
         * HALT. Keep the allocation pinned until its producer published. */
        for (unsigned n = bank->consumed; n < bank->total; ++n)
            if (!__atomic_load_n(&bank->ready[n % PF_EVENT_RECORDS], __ATOMIC_ACQUIRE))
                return LKL_EBUSY;
        for (unsigned n = bank->cpu_consumed; n < bank->cpu_total; ++n)
            if (!__atomic_load_n(&bank->ready[PF_EVENT_RECORDS +
                                              n % PF_CPU_RESERVED], __ATOMIC_ACQUIRE))
                return LKL_EBUSY;
        if (__atomic_load_n(&bank->paths.finished, __ATOMIC_ACQUIRE) != bank->path_total)
            return LKL_EBUSY;
        for (unsigned n = bank->consumed; n < bank->total; ++n)
            pf_abandon_record(bank, n % PF_EVENT_RECORDS);
        for (unsigned n = bank->cpu_consumed; n < bank->cpu_total; ++n)
            pf_abandon_record(bank, PF_EVENT_RECORDS + n % PF_CPU_RESERVED);
        __atomic_store_n(&bank->consumed, bank->total, __ATOMIC_RELEASE);
        __atomic_store_n(&bank->cpu_consumed, bank->cpu_total, __ATOMIC_RELEASE);
    }
    host_kfree(pf.allocation);
    pf.allocation = NULL;
    for (unsigned i = 0; i < PF_BANKS; ++i)
        __atomic_store_n(&pf.bank[i].phase, PF_BANK_FREE, __ATOMIC_RELAXED);
    return 0;
}

static int
pf_start_windows(void)
{
    if (pf.coordinator && pf.printer)
        return 0;
    if (pf.allocation)
        return LKL_EBUSY;
    pf.allocation = host_kmalloc(PF_BANKS * PF_RECORDS * sizeof(*pf.allocation), 0);
    if (!pf.allocation)
        return LKL_ENOMEM;
    for (unsigned i = 0; i < PF_BANKS; ++i)
        pf.bank[i].row = pf.allocation + i * PF_RECORDS;
    __atomic_store_n(&pf.stop, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&pf.skipped, 0, __ATOMIC_RELAXED);
    pf_thr_reset();
    pf.printer = host_thread_create_named(pf_printer, NULL, "lkl-pf");
    if (pf.printer && lkl_pf_core_enabled(LKL_PF_CORE_COORD))
        pf.coordinator = host_thread_create_named(pf_coordinator, NULL, "lkl-pf-clock");
    if (pf.printer && (!lkl_pf_core_enabled(LKL_PF_CORE_COORD) || pf.coordinator))
        return 0;
    (void)lkl_pf_stop();
    return LKL_ENOMEM;
}

/* The window machinery (banks, printer, coordinator) runs for core_rec / core_coord, as before.  The hb / vitals / crash thread also runs for `gasp`, with
 * or without it, so the last-gasp stream works with every pf window layer off. */
int
lkl_pf_start(void)
{
    const int windows = lkl_pf_core_enabled(LKL_PF_CORE_REC) || lkl_pf_core_enabled(LKL_PF_CORE_COORD);
    int e;

    if (windows) {
        e = pf_start_windows();
        if (e)
            return e;
    } else if (!pf.hb && !pf.gc) {
        __atomic_store_n(&pf.stop, 0, __ATOMIC_RELEASE);
    }
    if (!pf.hb && (pf.coordinator || lkl_pf_core_enabled(LKL_PF_CORE_GASP)))
        pf.hb = host_thread_create_named(pf_hb, NULL, "lkl-pf-hb");   /* diagnostic only: a failed start is not an error */
    if (!pf.gc && ps5_gpuhang_report)
        pf.gc = host_thread_create_named(pf_gc, NULL, "lkl-pf-gc");   /* likewise; runs with every pf layer off */
    return 0;
}

/* Read-only view of the newest bank for the panic dump (ps5_diag/ps5_panicdump.c, entered from a panic: no lock, no allocation, plain loads of what the producers published).  The newest bank is the one
 * whose admission epoch (window + 1 in bits 32..) is larger; its rows are [0, claimed) and its path table [0, claimed paths).  0, or -1 when no bank was ever allocated. */
int
lkl_pf_panic_view(struct ps5_pd_pfview *v)
{
    const struct pf_bank *best = NULL;
    uint64_t best_epoch = 0;
    unsigned i, n;

    if (!pf.allocation)
        return -1;
    for (i = 0; i < PF_BANKS; i++) {
        const uint64_t e = __atomic_load_n(&pf.bank[i].records.tickets, __ATOMIC_RELAXED) >> 32;

        if (pf.bank[i].row && (!best || e > best_epoch)) {
            best = &pf.bank[i];
            best_epoch = e;
        }
    }
    if (!best)
        return -1;
    n = (unsigned)(__atomic_load_n(&best->records.tickets, __ATOMIC_RELAXED) & PF_COUNT_MASK);
    v->w = best_epoch ? best_epoch - 1 : 0;
    v->rows = best->row;
    v->nrows = n > PF_EVENT_RECORDS ? PF_EVENT_RECORDS : n;
    v->row_size = (unsigned)sizeof(*best->row);
    v->total_rows = n;
    n = (unsigned)(__atomic_load_n(&best->paths.tickets, __ATOMIC_RELAXED) & PF_COUNT_MASK);
    v->paths = best->path;
    v->npaths = n > PF_PATHS ? PF_PATHS : n;
    v->path_size = (unsigned)sizeof(best->path[0]);
    return 0;
}

#endif /* LKL_TARGET_PF */
