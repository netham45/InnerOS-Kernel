/*
 * ps5_hostwait.c - where the blk host file calls wait inside Sony's kernel (docs/PS5_FIRST_CORE_RUN.md "Host-call wait sampler").
 *
 * Each blk worker publishes {op, start tsc, struct thread pointer} for the span of kern_preadv / kern_pwritev / kern_fsync (core/host/lkl_hostwait.h, lock-free).  This sampler kthread, a
 * pf subsystem toggled by the core BOOT option pf=core_hostwait, wakes every HW_TICK_NS inside each pf capture window and, for every worker found inside a host call, reads that thread's
 * scheduler state straight from its struct thread: td_state, td_inhibitors, td_wchan / td_wmesg (sleepq_add), td_blocked / td_lockname (turnstile_wait), td_oncpu.  A thread that is switched out
 * also has its saved frame pointer read from the pcb (cpu_switch) and its return addresses walked up its own kernel stack (the kernel is built with frame pointers).  The window's samples are
 * folded into a histogram keyed by (op, state, wmesg, lock name, top five frames, cpu when running) and the top entries are printed when the window closes:
 *
 *   ps5: blk hostwait op=write state=sleep wmesg=vmwait lock=- wchan=0x... f0=+0x.. f1=+0x.. f2=+0x.. f3=+0x.. f4=+0x.. n=.. pct=.. inh=0x.. cpu=-
 *   ps5: blk hostwait total win=.. ticks=.. busy=.. samples=.. ... cov=..%
 *
 * Safety: the sampler never takes a lock and never calls into the kernel.  Every dereference is of the sampled thread's own struct thread (a worker thread the core created; it clears its slot
 * before it can exit), of its pcb and frames after both were proven to lie inside [td_kstack, td_kstack + pages * unit), or of a name string proven to lie in the kernel text envelope or in
 * the core blob.  Return addresses are only compared and converted to text offsets, never followed.  The sampler runs at priority 767, below the guest.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_target.h"
#include "lkl_hostwait.h"
#if LKL_TARGET_PF

#include "lkl_pf.h"
#include "host_internal.h"
#include "ps5_hostwait.h"
#include "ps5_pri.h"

#define OPS (&lkl_core_host_ops)
#define LU(x) ((unsigned long long)(x))

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
extern unsigned long long ps5_pri_text_base(void);              /* ps5_pri.c: the kernel text base ps5_pri_bind was given */
extern char __core_text_start[] LKL_HIDDEN, __core_data_end[] LKL_HIDDEN;      /* blob-ps5.lds: the core image */

#define HW_TAB        256u              /* histogram entries per window */
#define HW_TOP        12u               /* entries printed per window */
#define HW_TICK_NS    250000ull         /* sampler period while inside a window (the kernel's timed sleep may round it up: the total line reports the real one) */
#define HW_IDLE_NS    1000000ull        /* between windows / recorder not armed */
#define HW_LONG_MS    250u              /* a send to the renderer this old is reported */
#define HW_LONG_POLL_NS 100000000ull    /* how often it is looked for between windows */
#define HW_CPU_NONE   0xffu             /* td_oncpu NOCPU */
#define HW_PRIORITY   767u

struct lkl_hw_pub lkl_hw_pub;

struct hw_ent {
    lkl_u64 wmesg, lock, wchan;
    lkl_u64 frame[HW_FRAMES];
    lkl_u32 op, state, inhib, nframes;
    lkl_s32 cpu;
    lkl_u32 n, used;
};

static struct {
    struct hw_ent e[HW_TAB];
    lkl_u32 samples, full, scans;
    lkl_u32 rej[HW_REJ_COUNT];
    lkl_u32 state_n[HW_ST_COUNT];
} hw;

static struct {
    lkl_u32 stop;
    lkl_u64 tid;
    struct hw_env env;
    lkl_u32 windows;
    lkl_u64 long_tsc;       /* when the last gpu-send-long line was printed */
} hwt;

static const char *const hw_op_name[LKL_HW_OPS] = { "none", "read", "write", "fsync", "gpusend" };
static const char *const hw_state_name[HW_ST_COUNT] = { "run", "sleep", "lock", "inhib", "canrun", "runq", "inact", "other" };

static inline int in_range(lkl_u64 a, lkl_u64 lo, lkl_u64 hi)
{
    return a >= lo && a < hi;
}

static inline lkl_u32 rd32(lkl_u64 a)
{
    return *(const volatile lkl_u32 *)(unsigned long)a;
}

static inline lkl_u64 rd64(lkl_u64 a)
{
    return *(const volatile lkl_u64 *)(unsigned long)a;
}

/* Up to HW_NAME characters of the NUL-terminated string at p, only if p lies in the kernel image [text_lo, img_hi) (text and the rodata above it, where every wmesg and lock name is) or in
 * the core blob (and never reading past the end of that range).  "-" is a NULL pointer, "?" a pointer in neither range.  Unprintable bytes and blanks become '_'. */
static void hw_name(const struct hw_env *e, lkl_u64 p, char *dst)
{
    lkl_u64 hi;
    lkl_u32 i = 0;

    for (i = 0; i <= HW_NAME; i++)
        dst[i] = 0;
    if (p == 0) {
        dst[0] = '-';
        return;
    }
    if (in_range(p, e->text_lo, e->img_hi))
        hi = e->img_hi;
    else if (in_range(p, e->core_lo, e->core_hi))
        hi = e->core_hi;
    else {
        dst[0] = '?';
        return;
    }
    for (i = 0; i < HW_NAME && p + i < hi; i++) {
        char c = *(const volatile char *)(unsigned long)(p + i);

        if (c == 0)
            break;
        dst[i] = (c > ' ' && c < 127) ? c : '_';
    }
}

static lkl_u64 name_word(const char *s)
{
    lkl_u64 w = 0;
    lkl_u32 i;

    for (i = 0; i < HW_NAME; i++)
        w |= (lkl_u64)(unsigned char)s[i] << (8u * i);
    return w;
}

static void word_name(lkl_u64 w, char *dst)
{
    lkl_u32 i;

    for (i = 0; i < HW_NAME; i++)
        dst[i] = (char)(w >> (8u * i));
    dst[HW_NAME] = 0;
}

unsigned hw_read_thread(const struct hw_env *e, lkl_u64 td, lkl_u32 op, struct hw_sample *out)
{
    lkl_u32 state, inhib, state2, i;
    lkl_u64 kstack, top, pcb, rbp, rip, fp, wchan = 0, wchan2 = 0;
    lkl_u32 pages;

    for (i = 0; i < sizeof(*out); i++)
        ((volatile char *)out)[i] = 0;
    out->op = op;
    out->cpu = -1;
    if (td < e->kva_min || td == ~0ull || (td & 7u))
        return HW_REJ_TD;
    state = rd32(td + e->o_state);
    inhib = rd32(td + e->o_inhib);
    out->inhib = inhib;
    if (state == e->tds_running) {
        lkl_u32 cpu = rd32(td + e->o_oncpu) & HW_CPU_NONE;

        out->state = HW_ST_RUN;
        out->cpu = cpu == HW_CPU_NONE ? -1 : (lkl_s32)cpu;
        return HW_OK;
    }
    if (state == e->tds_inhib)
        out->state = (inhib & e->tdi_sleeping) ? HW_ST_SLEEP : (inhib & e->tdi_lock) ? HW_ST_LOCK : HW_ST_INHIB;
    else if (state == e->tds_can_run)
        out->state = HW_ST_CANRUN;
    else if (state == e->tds_runq)
        out->state = HW_ST_RUNQ;
    else if (state == 0)
        out->state = HW_ST_INACT;
    else
        out->state = HW_ST_OTHER;
    hw_name(e, 0, out->wmesg);
    hw_name(e, 0, out->lock);
    if (out->state == HW_ST_SLEEP) {
        wchan = rd64(td + e->o_wchan);
        out->wchan = wchan;
        hw_name(e, rd64(td + e->o_wmesg), out->wmesg);
    } else if (out->state == HW_ST_LOCK) {
        /* the turnstile the thread is queued on identifies the contended lock while it is contended; its name is td_lockname */
        out->wchan = rd64(td + e->o_blocked);
        hw_name(e, rd64(td + e->o_lockname), out->lock);
    }

    /* The switched-out thread's saved registers: pcb and every frame must lie inside its own kernel stack. */
    kstack = rd64(td + e->o_kstack);
    pages = rd32(td + e->o_kpages);
    if (kstack < e->kva_min || kstack == ~0ull || (kstack & 7u) || pages == 0 || pages > 64u)
        return HW_REJ_STACK;
    top = kstack + (lkl_u64)pages * e->kstack_unit;
    pcb = rd64(td + e->o_pcb);
    if ((pcb & 7u) || pcb < kstack || pcb + e->o_pcb_rbp + 8u > top || pcb + e->o_pcb_rip + 8u > top)
        return HW_REJ_PCB;
    rbp = rd64(pcb + e->o_pcb_rbp);
    rip = rd64(pcb + e->o_pcb_rip);
    if (!in_range(rip, e->text_lo, e->text_hi))
        return HW_REJ_RIP;
    fp = rbp;
    while (out->nframes < HW_FRAMES) {
        lkl_u64 next, ret;

        if ((fp & 7u) || fp < kstack || fp + 16u > top)
            break;
        next = rd64(fp);
        ret = rd64(fp + 8u);
        if (!in_range(ret, e->text_lo, e->text_hi))
            break;
        out->frame[out->nframes++] = ret;
        if (next <= fp)
            break;
        fp = next;
    }

    /* A thread that ran meanwhile has a stale pcb: keep the sample only if its wait did not change under the read. */
    state2 = rd32(td + e->o_state);
    if (out->state == HW_ST_SLEEP)
        wchan2 = rd64(td + e->o_wchan);
    if (state2 != state || wchan2 != wchan)
        return HW_RACED;
    return HW_OK;
}

static lkl_u64 ent_hash(lkl_u32 op, lkl_u32 state, lkl_s32 cpu, lkl_u64 wmesg, lkl_u64 lock, const lkl_u64 *f)
{
    lkl_u64 h = 0xcbf29ce484222325ull;
    lkl_u64 v[HW_KEY_FRAMES + 5];
    lkl_u32 i;

    v[0] = op;
    v[1] = state;
    v[2] = (lkl_u64)(lkl_s64)cpu;
    v[3] = wmesg;
    v[4] = lock;
    for (i = 0; i < HW_KEY_FRAMES; i++)
        v[5 + i] = f[i];
    for (i = 0; i < HW_KEY_FRAMES + 5; i++) {
        h ^= v[i];
        h *= 0x100000001b3ull;
        h ^= h >> 29;
    }
    return h;
}

int hw_account(const struct hw_env *e, const struct hw_sample *s)
{
    lkl_u64 wm = name_word(s->wmesg), lk = name_word(s->lock);
    lkl_u64 key[HW_KEY_FRAMES] = { 0 };
    lkl_u32 i, idx;

    (void)e;
    for (i = 0; i < HW_KEY_FRAMES; i++)
        key[i] = s->frame[HW_SKIP + i];             /* zero beyond nframes */
    idx = (lkl_u32)ent_hash(s->op, s->state, s->cpu, wm, lk, key) & (HW_TAB - 1u);
    for (i = 0; i < HW_TAB; i++, idx = (idx + 1u) & (HW_TAB - 1u)) {
        struct hw_ent *t = &hw.e[idx];
        lkl_u32 j;

        if (!t->used) {
            t->used = 1;
            t->op = s->op;
            t->state = s->state;
            t->cpu = s->cpu;
            t->inhib = s->inhib;
            t->wmesg = wm;
            t->lock = lk;
            t->wchan = s->wchan;
            t->nframes = s->nframes;
            for (j = 0; j < HW_FRAMES; j++)
                t->frame[j] = s->frame[j];
            t->n = 1;
            hw.samples++;
            hw.state_n[s->state]++;
            return 0;
        }
        if (t->op != s->op || t->state != s->state || t->cpu != s->cpu || t->wmesg != wm || t->lock != lk)
            continue;
        for (j = 0; j < HW_KEY_FRAMES; j++)
            if (t->frame[HW_SKIP + j] != key[j])
                break;
        if (j != HW_KEY_FRAMES)
            continue;
        t->n++;
        hw.samples++;
        hw.state_n[s->state]++;
        return 0;
    }
    hw.full++;
    return 1;
}

void hw_window_reset(void)
{
    lkl_u32 i;

    for (i = 0; i < sizeof(hw); i++)
        ((volatile char *)&hw)[i] = 0;
}

unsigned hw_scan(const struct hw_env *e)
{
    unsigned found = 0, i;

    hw.scans++;
    for (i = 0; i < LKL_HW_SLOTS; i++) {
        const struct lkl_hw_slot *s = &lkl_hw_pub.slot[i];
        struct hw_sample smp;
        lkl_u32 q1, q2, op;
        lkl_u64 td;
        unsigned why;

        q1 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        if (!(q1 & 1u))
            continue;
        td = __atomic_load_n(&s->td, __ATOMIC_RELAXED);
        op = __atomic_load_n(&s->op, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        q2 = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
        if (q1 != q2 || td == 0 || op == LKL_HW_NONE || op >= LKL_HW_OPS)
            continue;
        found++;
        why = hw_read_thread(e, td, op, &smp);
        if (why != HW_OK) {
            hw.rej[why]++;
            continue;
        }
        (void)hw_account(e, &smp);
    }
    return found;
}

/* "+0x..": a kernel return address as its offset from the text base, or "-" */
static void frame_str(const struct hw_env *e, lkl_u64 addr, char *dst, lkl_u32 n)
{
    static const char hex[] = "0123456789abcdef";
    lkl_u64 off = addr - e->text_lo;
    lkl_u32 len = 0, digits = 1, i;
    lkl_u64 t;

    if (addr == 0 || n < 24u) {
        dst[0] = '-';
        dst[1] = 0;
        return;
    }
    for (t = off >> 4; t; t >>= 4)
        digits++;
    dst[len++] = '+'; dst[len++] = '0'; dst[len++] = 'x';
    for (i = 0; i < digits; i++)
        dst[len++] = hex[(off >> (4u * (digits - 1u - i))) & 15u];
    dst[len] = 0;
}

/* The frames of one sampled thread that the histogram would key on, as text offsets. */
static void key_frames(const struct hw_env *e, const struct hw_sample *s, char f[HW_KEY_FRAMES][24])
{
    lkl_u32 j;

    for (j = 0; j < HW_KEY_FRAMES; j++)
        frame_str(e, HW_SKIP + j < s->nframes ? s->frame[HW_SKIP + j] : 0, f[j], 24);
}

void hw_long_send(const struct hw_env *e, lkl_u64 now_tsc, lkl_u64 *reported_tsc)
{
    unsigned i;

    if (*reported_tsc && now_tsc - *reported_tsc < PF_TSC_KHZ * 1000ull)
        return;
    for (i = 0; i < LKL_HW_SLOTS; i++) {
        const struct lkl_hw_slot *s = &lkl_hw_pub.slot[i];
        struct hw_sample smp;
        char f[HW_KEY_FRAMES][24];
        lkl_u32 q1, op;
        lkl_u64 td, tsc;

        q1 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        if (!(q1 & 1u))
            continue;
        td = __atomic_load_n(&s->td, __ATOMIC_RELAXED);
        tsc = __atomic_load_n(&s->tsc, __ATOMIC_RELAXED);
        op = __atomic_load_n(&s->op, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (q1 != __atomic_load_n(&s->seq, __ATOMIC_RELAXED) || op != LKL_HW_GPUSEND || td == 0 || now_tsc < tsc || now_tsc - tsc < PF_TSC_KHZ * (lkl_u64)HW_LONG_MS)
            continue;
        if (hw_read_thread(e, td, op, &smp) != HW_OK)
            continue;                                   /* it ran while we looked: the next pass samples again */
        key_frames(e, &smp, f);
        lkl_printf("ps5: gpu-send-long ms=%llu state=%s wmesg=%s lock=%s f0=%s f1=%s f2=%s f3=%s f4=%s\n", LU((now_tsc - tsc) / PF_TSC_KHZ), hw_state_name[smp.state],
                   smp.wmesg[0] ? smp.wmesg : "-", smp.lock[0] ? smp.lock : "-", f[0], f[1], f[2], f[3], f[4]);
        *reported_tsc = now_tsc;
        return;
    }
}

static lkl_u64 tsc_ns(lkl_u64 tsc)
{
    return (tsc / PF_TSC_KHZ) * 1000000ull + (tsc % PF_TSC_KHZ) * 1000000ull / PF_TSC_KHZ;
}

void hw_emit(const struct hw_env *e, lkl_u32 window, lkl_u32 ticks, lkl_u32 busy, lkl_u64 tick_ns)
{
    lkl_u64 calls[LKL_HW_OPS], op_ns[LKL_HW_OPS], lost, host_ns = 0, ncalls = 0;
    lkl_u32 printed[HW_TOP], np = 0, k, i, rej = 0;

    for (i = 0; i < LKL_HW_OPS; i++) {
        lkl_u64 tsc;

        calls[i] = __atomic_exchange_n(&lkl_hw_pub.calls[i], 0, __ATOMIC_RELAXED);
        tsc = __atomic_exchange_n(&lkl_hw_pub.host_tsc[i], 0, __ATOMIC_RELAXED);
        ncalls += calls[i];
        op_ns[i] = tsc_ns(tsc);
        host_ns += op_ns[i];
    }
    lost = __atomic_exchange_n(&lkl_hw_pub.lost, 0, __ATOMIC_RELAXED);
    for (i = 1; i < HW_REJ_COUNT; i++)
        rej += hw.rej[i];
    if (ncalls == 0 && hw.samples == 0 && rej == 0)
        return;                                         /* nothing went through the host this window: stay quiet */
    for (k = 0; k < HW_TOP; k++) {
        lkl_u32 best = HW_TAB, j;
        lkl_u32 bn = 0;
        struct hw_ent *t;
        char wm[HW_NAME + 1], lk[HW_NAME + 1], ws[24], f[HW_KEY_FRAMES][32];
        lkl_u32 pct10;

        for (j = 0; j < HW_TAB; j++) {
            lkl_u32 q;

            if (!hw.e[j].used || hw.e[j].n <= bn)
                continue;
            for (q = 0; q < np; q++)
                if (printed[q] == j)
                    break;
            if (q != np)
                continue;
            best = j;
            bn = hw.e[j].n;
        }
        if (best == HW_TAB)
            break;
        printed[np++] = best;
        t = &hw.e[best];
        word_name(t->wmesg, wm);
        word_name(t->lock, lk);
        if (wm[0] == 0) { wm[0] = '-'; }
        if (lk[0] == 0) { lk[0] = '-'; }
        if (t->wchan) {
            static const char hex[] = "0123456789abcdef";
            lkl_u32 d, len = 0;

            ws[len++] = '0'; ws[len++] = 'x';
            for (d = 0; d < 16u; d++)
                ws[len++] = hex[(t->wchan >> (60u - 4u * d)) & 15u];
            ws[len] = 0;
        } else {
            ws[0] = '-';
            ws[1] = 0;
        }
        for (j = 0; j < HW_KEY_FRAMES; j++)
            frame_str(e, t->frame[HW_SKIP + j], f[j], sizeof(f[j]));
        pct10 = (lkl_u32)((lkl_u64)t->n * 1000ull / hw.samples);
        lkl_printf("ps5: blk hostwait op=%s state=%s wmesg=%s lock=%s wchan=%s f0=%s f1=%s f2=%s f3=%s f4=%s n=%u pct=%u.%u inh=%x cpu=%d\n", hw_op_name[t->op], hw_state_name[t->state],
                   wm, lk, ws, f[0], f[1], f[2], f[3], f[4], t->n, pct10 / 10u, pct10 % 10u, t->inhib, (int)t->cpu);
    }
    {
        lkl_u32 cov10 = 0;

        if (host_ns)
            cov10 = (lkl_u32)(((lkl_u64)(hw.samples + rej) * tick_ns * 1000ull) / host_ns);
        lkl_printf("ps5: blk hostwait states run=%u sleep=%u lock=%u rej=%u td=%u stk=%u pcb=%u rip=%u race=%u full=%u lost=%llu\n", hw.state_n[HW_ST_RUN], hw.state_n[HW_ST_SLEEP],
                   hw.state_n[HW_ST_LOCK], rej, hw.rej[HW_REJ_TD] + hw.rej[HW_REJ_ONCPU], hw.rej[HW_REJ_STACK], hw.rej[HW_REJ_PCB], hw.rej[HW_REJ_RIP], hw.rej[HW_RACED], hw.full, LU(lost));
        lkl_printf("ps5: blk hostwait total win=%u ticks=%u busy=%u samples=%u cov=%u.%u%% host_us=%llu tick_us=%llu calls=r:%llu/w:%llu/f:%llu/g:%llu us=r:%llu/w:%llu/f:%llu/g:%llu\n", window,
                   ticks, busy, hw.samples, cov10 / 10u, cov10 % 10u, LU(host_ns / 1000ull), LU(tick_ns / 1000ull), LU(calls[LKL_HW_READ]), LU(calls[LKL_HW_WRITE]), LU(calls[LKL_HW_FSYNC]),
                   LU(calls[LKL_HW_GPUSEND]), LU(op_ns[LKL_HW_READ] / 1000ull), LU(op_ns[LKL_HW_WRITE] / 1000ull), LU(op_ns[LKL_HW_FSYNC] / 1000ull), LU(op_ns[LKL_HW_GPUSEND] / 1000ull));
    }
}

int hw_env_bind(struct hw_env *e, lkl_u64 text_base)
{
    e->text_lo = text_base;
    e->text_hi = text_base + PS5_HW_KTEXT_BYTES;
    /* names (wmesg, lock names) live in the rodata above the text: the firmware table's image extent bounds them; never below the text end */
    e->img_hi = text_base + PS5_HW_KIMAGE_BYTES;
    if (e->img_hi < e->text_hi)
        e->img_hi = e->text_hi;
    e->core_lo = (lkl_u64)(unsigned long)__core_text_start;
    e->core_hi = (lkl_u64)(unsigned long)__core_data_end;
    e->kva_min = 0xffff800000000000ull;
    e->kstack_unit = LKL_TARGET_KSTACK_UNIT;
    e->o_state = (lkl_u32)PS5_HW_TD_STATE;
    e->o_oncpu = (lkl_u32)PS5_HW_TD_ONCPU;
    e->o_pcb = (lkl_u32)PS5_HW_TD_PCB;
    e->o_kstack = (lkl_u32)PS5_HW_TD_KSTACK;
    e->o_kpages = (lkl_u32)PS5_HW_TD_KPAGES;
    e->o_inhib = (lkl_u32)PS5_HW_TD_INHIBITORS;
    e->o_wchan = (lkl_u32)PS5_HW_TD_WCHAN;
    e->o_wmesg = (lkl_u32)PS5_HW_TD_WMESG;
    /* Optional IDs: without either, the sampler is off (below). */
    if (ps5_fw_has(PS5_FW_PS5_OFF_TD_BLOCKED) && ps5_fw_has(PS5_FW_PS5_OFF_TD_LOCKNAME)) {
        e->o_blocked = (lkl_u32)PS5_HW_TD_BLOCKED;
        e->o_lockname = (lkl_u32)PS5_HW_TD_LOCKNAME;
    } else {
        static int said;

        e->o_blocked = e->o_lockname = 0;
        if (!said)
            lkl_printf("hostwait: off: firmware IDs ps5.off.td_blocked / ps5.off.td_lockname did not resolve\n");
        said = 1;
    }
    e->o_pcb_rbp = (lkl_u32)PS5_HW_PCB_RBP;
    e->o_pcb_rip = (lkl_u32)PS5_HW_PCB_RIP;
    e->tds_running = (lkl_u32)PS5_HW_TDS_RUNNING;
    e->tds_can_run = (lkl_u32)PS5_HW_TDS_CAN_RUN;
    e->tds_runq = (lkl_u32)PS5_HW_TDS_RUNQ;
    e->tds_inhib = (lkl_u32)PS5_HW_TDS_INHIB;
    e->tdi_sleeping = (lkl_u32)PS5_HW_TDI_SLEEPING;
    e->tdi_lock = (lkl_u32)PS5_HW_TDI_LOCK;
    /* every offset and state a sample needs must have been resolved; a zero state/offset means the firmware table does not provide it */
    return e->text_hi > e->text_lo && e->o_state && e->o_inhib && e->o_wchan && e->o_wmesg && e->o_blocked && e->o_lockname && e->o_pcb && e->o_kstack && e->o_kpages &&
           e->o_pcb_rbp && e->o_pcb_rip && e->tds_running && e->tdi_sleeping && e->tdi_lock ? 0 : -1;
}

/* One line saying where a lease owner that is not on a CPU waits (core/entry/lease.c): the thread is pinned, so it cannot exit, and its stack cannot go, under the read. */
static struct hw_env lease_env;
static int lease_env_state;                 /* 0 not tried, 1 usable, -1 the firmware table lacks a field */

void lkl_target_lease_wait_report(unsigned cpu, lkl_u64 owner)
{
    struct hw_sample s;
    char f[HW_KEY_FRAMES][24];
    void *proc;
    unsigned why;

    if (lease_env_state == 0)
        lease_env_state = ps5_pri_text_base() != 0 && hw_env_bind(&lease_env, ps5_pri_text_base()) == 0 ? 1 : -1;
    if (lease_env_state < 0 || (proc = lkl_host_thread_pin((void *)(unsigned long)owner)) == 0)
        return;
    why = hw_read_thread(&lease_env, owner, LKL_HW_NONE, &s);
    lkl_host_thread_unpin(proc);
    if (why != HW_OK)
        return;                             /* it ran while we looked, or has no readable stack: the next report samples again */
    key_frames(&lease_env, &s, f);
    lkl_printf("ps5: lease-long-wait cpu=%u owner=%llx state=%s wmesg=%s lock=%s f0=%s f1=%s f2=%s f3=%s f4=%s\n", cpu, LU(owner), hw_state_name[s.state],
               s.wmesg[0] ? s.wmesg : "-", s.lock[0] ? s.lock : "-", f[0], f[1], f[2], f[3], f[4]);
}

/* A window counts the host calls that finished inside it (counted at leave, with their time, so calls and host time always cover the same set). */
static void pub_counters_reset(void)
{
    lkl_u32 i;

    for (i = 0; i < LKL_HW_OPS; i++) {
        (void)__atomic_exchange_n(&lkl_hw_pub.calls[i], 0, __ATOMIC_RELAXED);
        (void)__atomic_exchange_n(&lkl_hw_pub.host_tsc[i], 0, __ATOMIC_RELAXED);
    }
    (void)__atomic_exchange_n(&lkl_hw_pub.lost, 0, __ATOMIC_RELAXED);
}

static void hw_thread(void *unused)
{
    lkl_u32 ticks = 0, busy = 0;
    lkl_u64 start_ns = 0;
    int active = 0;

    (void)unused;
    if (!ps5_pf_priority("hostwait", HW_PRIORITY))
        return;
    while (!__atomic_load_n(&hwt.stop, __ATOMIC_ACQUIRE)) {
        lkl_u64 tsc = __builtin_ia32_rdtsc();
        lkl_u64 phase = tsc % PF_PERIOD_TSC;
        lkl_u64 now, wait_ns;
        int on, r;

        if (!active && phase >= PF_WINDOW_TSC) {
            lkl_u64 delay = (PF_PERIOD_TSC - phase) * 1000000ull / PF_TSC_KHZ;

            wait_ns = delay > HW_IDLE_NS ? delay : HW_IDLE_NS;
            if (wait_ns > HW_LONG_POLL_NS)
                wait_ns = HW_LONG_POLL_NS;
        } else {
            wait_ns = active ? HW_TICK_NS : HW_IDLE_NS;
        }
        r = host_wait_ne_timed(&hwt.stop, 0, wait_ns);
        if (r != 2)                         /* stop requested, or the core is DEAD */
            break;
        if (lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING)
            continue;
        hw_long_send(&hwt.env, __builtin_ia32_rdtsc(), &hwt.long_tsc);
        now = lkl_pf_now_ns();
        on = lkl_pf_on(now);
        if (on) {
            if (!active) {
                hw_window_reset();
                pub_counters_reset();
                ticks = busy = 0;
                start_ns = now;
            }
            ticks++;
            if (hw_scan(&hwt.env))
                busy++;
        } else if (active) {
            hwt.windows++;
            hw_emit(&hwt.env, hwt.windows, ticks, busy, ticks ? (now - start_ns) / ticks : 0);
        }
        active = on;
    }
}

int lkl_target_hostwait_start(void)
{
    lkl_u64 text;

    if (hwt.tid != 0)
        return 0;
    if (!lkl_pf_core_enabled(LKL_PF_CORE_HOSTWAIT))
        return 0;
    text = ps5_pri_text_base();
    if (text == 0 || hw_env_bind(&hwt.env, text) != 0) {
        lkl_printf("ps5: blk hostwait unavailable (kernel text %llx, firmware table lacks the thread-state fields)\n", LU(text));
        return 0;
    }
    hwt.stop = 0;
    hwt.windows = 0;
    hw_window_reset();
    hwt.tid = OPS->thread_create(hw_thread, (void *)0);
    if (hwt.tid == 0)
        return LKL_ENOMEM;
    __atomic_store_n(&lkl_hw_pub.on, 1, __ATOMIC_RELEASE);
    lkl_printf("ps5: blk hostwait on tick_us=%llu top=%u frames=%u skip=%u\n", LU(HW_TICK_NS / 1000ull), HW_TOP, HW_FRAMES, HW_SKIP);
    return 0;
}

int lkl_target_hostwait_stop(void)
{
    if (hwt.tid == 0)
        return 0;
    __atomic_store_n(&lkl_hw_pub.on, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&hwt.stop, 1, __ATOMIC_RELEASE);
    lkl_host_wake(&hwt.stop);
    if (lkl_host_thread_join_bounded(hwt.tid, 100) != 0)
        return LKL_EBUSY;
    hwt.tid = 0;
    return 0;
}

#endif /* LKL_TARGET_PF */
