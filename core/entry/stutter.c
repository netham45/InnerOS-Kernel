/* stutter.c - see stutter.h. */
#include "stutter.h"

extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) __attribute__((visibility("hidden")));

#define ST_LINE 199

static const char *const st_cls_name[] = { "futex", "ioctl", "io", "poll", "sleep", "fault", "kern", "sys" };

static void
st_copy_comm(char *to, const char *from)
{
    unsigned i;

    for (i = 0; i < 15 && from[i] != '\0'; i++)
        to[i] = from[i] == ' ' ? '_' : from[i];
    to[i] = '\0';
}

void
lkl_st_reset(struct lkl_st *s)
{
    unsigned long i;
    volatile char *p = (volatile char *)s;

    for (i = 0; i < sizeof(*s); i++)
        p[i] = 0;
}

void
lkl_st_note_name(struct lkl_st *s, lkl_u32 tid, const char *comm)
{
    struct lkl_st_name *n = &s->name[tid % LKL_ST_NAMES];

    if (tid != 0 && __atomic_load_n(&n->tid, __ATOMIC_RELAXED) != tid) {        /* benign race: a torn name is one odd line */
        st_copy_comm(n->comm, comm);
        __atomic_store_n(&n->tid, tid, __ATOMIC_RELAXED);
    }
}

static const char *
st_name(const struct lkl_st *s, lkl_u32 tid)
{
    const struct lkl_st_name *n = &s->name[tid % LKL_ST_NAMES];

    if (tid == 0)
        return "irq";                                   /* woken from interrupt context: a device completion or a timer */
    return n->tid == tid ? n->comm : "?";
}

unsigned
lkl_st_class(unsigned nr, int ia32)
{
    if (nr == 0x7fffu)
        return LKL_ST_KERNEL;
    if (ia32) {
        switch (nr) {
        case 240: case 422: case 449: return LKL_ST_FUTEX;
        case 54: return LKL_ST_IOCTL;
        case 3: case 4: case 5: case 118: case 180: case 181: return LKL_ST_IO;
        case 142: case 168: case 256: case 309: case 319: case 414: return LKL_ST_POLL;
        case 162: case 267: case 407: return LKL_ST_SLEEP;
        default: return LKL_ST_SYS;
        }
    }
    switch (nr) {
    case 202: case 449: return LKL_ST_FUTEX;
    case 16: return LKL_ST_IOCTL;
    case 0: case 1: case 2: case 17: case 18: case 19: case 20: case 74: case 75: case 257: return LKL_ST_IO;
    case 7: case 23: case 232: case 270: case 271: case 281: case 441: return LKL_ST_POLL;
    case 35: case 230: return LKL_ST_SLEEP;
    default: return LKL_ST_SYS;
    }
}

lkl_u64
lkl_st_object(unsigned cls, lkl_u64 a0, lkl_u64 a1)
{
    if (cls == LKL_ST_IOCTL)
        return (lkl_u64)(lkl_u32)a1 << 32 | (lkl_u32)a0;        /* request, fd */
    return a0;
}

void
lkl_st_note_wait(struct lkl_st *s, lkl_u64 now_ns, const struct lkl_stutter_note *n)
{
    /* attrs as the guest packs them (lkl_pf_wait_begin): state low32, class 39:32, CPU 47:40, ia32 48, syscall nr 63:49. */
    const unsigned nr = (unsigned)(n->attrs >> 49), ia32 = (unsigned)(n->attrs >> 48) & 1u;
    const unsigned cls = lkl_st_class(nr, (int)ia32);
    const lkl_u64 i = __atomic_fetch_add(&s->whead, 1, __ATOMIC_RELAXED);
    struct lkl_st_wait *w = &s->wait[i % LKL_ST_WAITS];

    lkl_st_note_name(s, n->tid, n->comm);
    lkl_st_note_name(s, n->waker, n->wcomm);
    __atomic_store_n(&w->seq, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    w->end_ns = now_ns;
    w->block_ns = n->block_ns;
    w->run_ns = n->run_ns;
    /* The guest packs the object of a wait as lkl_pf_wait_begin does: a legacy futex keeps the op in the top 16 bits, an ioctl is request:fd; a kernel wait has no syscall: its caller is the object. */
    w->obj = cls == LKL_ST_FUTEX ? n->object & ((1ull << 48) - 1u) : cls == LKL_ST_KERNEL ? n->site : n->object;
    w->tid = n->tid;
    w->waker = n->waker;
    w->cls = cls;
    w->nr = nr;
    __atomic_store_n(&w->seq, i + 1, __ATOMIC_RELEASE);
}

void
lkl_st_note_sample(struct lkl_st *s, const struct lkl_st_sample *sample)
{
    s->sample[s->shead % LKL_ST_SAMPLES] = *sample;
    s->shead++;
}

void
lkl_st_note_late(struct lkl_st *s, lkl_u64 now_ns, lkl_u64 len_ns)
{
    const lkl_u64 i = s->lhead;
    struct lkl_st_late_req *r = &s->late[i % LKL_ST_LATES];

    __atomic_store_n(&r->seq, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    r->end_ns = now_ns;
    r->len_ns = len_ns;
    __atomic_store_n(&r->seq, i + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s->lhead, i + 1, __ATOMIC_RELEASE);
}

/* A table of probes of eight from the key's hash: the key's row, a free one, or the smallest (its total is what `ns` says), which is given up. */
#define ST_FIND(tab, size, hash, match, free_row, weight, out)                                  \
    do {                                                                                        \
        unsigned h_ = (unsigned)((hash) % (size)), j_, v_ = h_;                                 \
        (out) = 0;                                                                              \
        for (j_ = 0; j_ < 8u; j_++) {                                                           \
            __typeof__(&(tab)[0]) e = &(tab)[(h_ + j_) % (size)];                               \
            if (match) { (out) = e; break; }                                                    \
            if (free_row) { (out) = e; break; }                                                 \
            if ((tab)[(h_ + j_) % (size)].weight < (tab)[v_].weight) v_ = (h_ + j_) % (size);   \
        }                                                                                       \
        if ((out) == 0) { (out) = &(tab)[v_]; (out)->weight = 0; (out)->tid = 0; }              \
    } while (0)

static lkl_u64
st_hash(lkl_u32 tid, lkl_u32 waker, lkl_u64 obj, lkl_u32 cls)
{
    return ((obj + cls) * 0x9E3779B97F4A7C15ull >> 20) ^ (lkl_u64)tid * 0x100000001b3ull ^ waker;
}

static void
st_edge_add(struct lkl_st *s, const struct lkl_st_wait *w)
{
    struct lkl_st_edge *e_;
    const lkl_u64 h = st_hash(w->tid, w->waker, w->obj, w->cls);

    ST_FIND(s->edge, LKL_ST_EDGES, h, e->tid == w->tid && e->waker == w->waker && e->obj == w->obj && e->cls == w->cls, e->tid == 0, ns, e_);
    if (e_->tid == 0) {
        e_->tid = w->tid;
        e_->waker = w->waker;
        e_->obj = w->obj;
        e_->cls = w->cls;
        e_->n = 0;
        e_->ns = e_->max_ns = e_->run_ns = e_->run_max_ns = 0;
    }
    e_->n++;
    e_->ns += w->block_ns + w->run_ns;                  /* a preemption is all wake-to-run */
    e_->run_ns += w->run_ns;
    if (w->block_ns + w->run_ns > e_->max_ns)
        e_->max_ns = w->block_ns + w->run_ns;
    if (w->run_ns > e_->run_max_ns)
        e_->run_max_ns = w->run_ns;
}

static int
st_wait_read(const struct lkl_st *s, lkl_u64 i, struct lkl_st_wait *out)
{
    const struct lkl_st_wait *w = &s->wait[i % LKL_ST_WAITS];

    if (__atomic_load_n(&w->seq, __ATOMIC_ACQUIRE) != i + 1)
        return 0;
    *out = *w;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&w->seq, __ATOMIC_RELAXED) == i + 1;
}

static struct lkl_st_frame_thread *
st_frame_thread(struct lkl_st *s, unsigned *n, lkl_u32 tid)
{
    unsigned i, k;

    for (i = 0; i < *n; i++)
        if (s->frame[i].tid == tid)
            return &s->frame[i];
    if (*n == LKL_ST_THREADS)
        return 0;
    for (k = 0; k < sizeof(s->frame[*n]) / sizeof(lkl_u64); k++)
        ((lkl_u64 *)&s->frame[*n])[k] = 0;
    s->frame[*n].tid = tid;
    return &s->frame[(*n)++];
}

/* How much of a thread's frame was lost to waiting: its longest wait, or the time it was sampled queued or blocked, whichever is more. */
static lkl_u64
st_lost(const struct lkl_st_frame_thread *t)
{
    const lkl_u64 sampled = (lkl_u64)(t->samples[LKL_ST_QUEUED] + t->samples[LKL_ST_BLOCKED]) * LKL_ST_SAMPLE_MS * 1000000ull;

    return t->ns > sampled ? t->ns : sampled;
}

static void
st_late_frame(struct lkl_st *s, lkl_u64 end_ns, lkl_u64 len_ns)
{
    const lkl_u64 start = end_ns > len_ns ? end_ns - len_ns : 0;
    unsigned n = 0, i, k;
    lkl_u64 j, whead = __atomic_load_n(&s->whead, __ATOMIC_ACQUIRE);

    s->win_late++;
    s->win_late_ns += len_ns;
    for (j = s->shead > LKL_ST_SAMPLES ? s->shead - LKL_ST_SAMPLES : 0; j < s->shead; j++) {
        const struct lkl_st_sample *p = &s->sample[j % LKL_ST_SAMPLES];
        struct lkl_st_frame_thread *t;
        unsigned sib = 0;

        if (p->t_ns <= start || p->t_ns > end_ns || (t = st_frame_thread(s, &n, p->tid)) == 0)
            continue;
        t->samples[p->state]++;
        if (p->state == LKL_ST_BLOCKED) {
            t->blk_cls = p->cls;
            t->blk_obj = p->obj;
        }
        if (p->state == LKL_ST_USER || p->state == LKL_ST_QUEUED) {
            lkl_u64 m;

            /* the samples of one tick are neighbours in the ring: was a thread of the same process waiting for a CPU then? */
            for (m = j + 1; m < s->shead && s->sample[m % LKL_ST_SAMPLES].t_ns == p->t_ns; m++)
                sib |= s->sample[m % LKL_ST_SAMPLES].tgid == p->tgid && s->sample[m % LKL_ST_SAMPLES].state == LKL_ST_QUEUED;
            for (m = j; m > 0 && j - (m - 1) < LKL_ST_SAMPLES && s->sample[(m - 1) % LKL_ST_SAMPLES].t_ns == p->t_ns; m--)
                sib |= s->sample[(m - 1) % LKL_ST_SAMPLES].tgid == p->tgid && s->sample[(m - 1) % LKL_ST_SAMPLES].state == LKL_ST_QUEUED;
            if (p->state == LKL_ST_USER)
                t->user_sib_queued += sib;
            if (p->rip != 0) {
                struct lkl_st_pc *c = 0;
                unsigned h = (unsigned)((p->rip * 0x9E3779B97F4A7C15ull >> 40) ^ p->tid), q, v;

                v = h % LKL_ST_PCS;
                for (q = 0; q < 8u; q++) {
                    struct lkl_st_pc *e = &s->pc[(h + q) % LKL_ST_PCS];
                    if (e->n == 0 || (e->rip == p->rip && e->tid == p->tid)) {
                        c = e;
                        break;
                    }
                    if (e->n < s->pc[v].n)
                        v = (h + q) % LKL_ST_PCS;
                }
                if (c == 0) {
                    c = &s->pc[v];
                    c->n = 0;
                }
                if (c->n == 0) {
                    c->rip = p->rip;
                    c->tid = p->tid;
                    c->sib_queued = c->queued = 0;
                }
                c->n++;
                c->sib_queued += sib;
                c->queued += p->state == LKL_ST_QUEUED;
            }
        }
    }
    for (j = whead > LKL_ST_WAITS ? whead - LKL_ST_WAITS : 0; j < whead; j++) {
        struct lkl_st_wait w;
        struct lkl_st_frame_thread *t;
        lkl_u64 from, to, ov;

        if (!st_wait_read(s, j, &w) || w.end_ns <= start)
            continue;
        from = w.end_ns - w.block_ns - w.run_ns;
        if (from >= end_ns || (t = st_frame_thread(s, &n, w.tid)) == 0)
            continue;
        to = w.end_ns < end_ns ? w.end_ns : end_ns;
        ov = to - (from > start ? from : start);
        if (ov > t->ns) {
            t->ns = ov;
            t->waker = w.waker;
            t->cls = w.cls;
            t->obj = w.obj;
        }
    }
    for (i = 0; i < n; i++) {
        const struct lkl_st_frame_thread *f = &s->frame[i];
        struct lkl_st_thread *th = 0;

        for (k = 0; k < LKL_ST_THREADS; k++)
            if (s->th[k].tid == f->tid || s->th[k].tid == 0) {
                th = &s->th[k];
                break;
            }
        if (th != 0) {
            th->tid = f->tid;
            th->user_sib_queued += f->user_sib_queued;
            for (k = 0; k < LKL_ST_STATES; k++)
                th->samples[k] += f->samples[k];
        }
        if (f->ns >= 2000000ull) {
            struct lkl_st_by *b_;
            const lkl_u64 h = st_hash(f->tid, f->waker, f->obj, f->cls);

            ST_FIND(s->by, LKL_ST_BY, h, e->tid == f->tid && e->waker == f->waker && e->obj == f->obj && e->cls == f->cls, e->tid == 0, ns, b_);
            if (b_->tid == 0) {
                b_->tid = f->tid;
                b_->waker = f->waker;
                b_->obj = f->obj;
                b_->cls = f->cls;
                b_->frames = 0;
                b_->ns = 0;
            }
            b_->frames++;
            b_->ns += f->ns;
        }
    }
    if (len_ns > s->worst_ns) {                          /* the worst frame's six most delayed threads */
        unsigned m;

        s->worst_ns = len_ns;
        for (m = 0; m < 6u; m++) {
            unsigned best = n;
            for (i = 0; i < n; i++)
                if (s->frame[i].tid != 0 && (best == n || st_lost(&s->frame[i]) > st_lost(&s->frame[best])))
                    best = i;
            if (best == n)
                break;
            s->worst[m] = s->frame[best];
            s->frame[best].tid = 0;
        }
        s->nworst = m;
    }
}

#define ST_EMIT(...)                                        \
    do {                                                    \
        host_snprintf(b, sizeof(b), __VA_ARGS__);           \
        line(ctx, b);                                       \
    } while (0)
#define MS(ns) ((unsigned long long)((ns) / 1000000ull))
#define US(ns) ((unsigned long long)((ns) / 1000ull))
#define SMS(n) ((unsigned long long)(n) * LKL_ST_SAMPLE_MS)

static void
st_print(struct lkl_st *s, lkl_u64 window_ns, const struct lkl_st_out *out)
{
    void (*const line)(void *, const char *) = out->line;
    void *const ctx = out->ctx;
    char b[ST_LINE];
    unsigned i, m;

    ST_EMIT("ps5: stutter win ms=%llu late=%u late_ms=%llu worst_ms=%llu waits=%llu lost=%llu", MS(window_ns), s->win_late, MS(s->win_late_ns), MS(s->worst_ns),
            (unsigned long long)s->win_waits, (unsigned long long)s->win_lost);
    for (m = 0; m < 8u; m++) {                           /* the wait-for graph's heaviest edges */
        struct lkl_st_edge *top = 0;

        for (i = 0; i < LKL_ST_EDGES; i++)
            if (s->edge[i].tid != 0 && (top == 0 || s->edge[i].ns > top->ns))
                top = &s->edge[i];
        if (top == 0)
            break;
        ST_EMIT("ps5: stutter edge %s:%u<-%s:%u %s=%llx n=%u ms=%llu max_us=%llu run_us=%llu run_max_us=%llu", st_name(s, top->tid), top->tid, st_name(s, top->waker), top->waker,
                st_cls_name[top->cls], (unsigned long long)top->obj, top->n, MS(top->ns), US(top->max_ns), US(top->run_ns / top->n), US(top->run_max_ns));
        top->tid = 0;
    }
    for (m = 0; m < 8u && s->win_late; m++) {
        struct lkl_st_by *top = 0;

        for (i = 0; i < LKL_ST_BY; i++)
            if (s->by[i].tid != 0 && (top == 0 || s->by[i].ns > top->ns))
                top = &s->by[i];
        if (top == 0)
            break;
        ST_EMIT("ps5: stutter late-by %s:%u<-%s:%u %s=%llx frames=%u ms=%llu", st_name(s, top->tid), top->tid, st_name(s, top->waker), top->waker, st_cls_name[top->cls],
                (unsigned long long)top->obj, top->frames, MS(top->ns));
        top->tid = 0;
    }
    for (m = 0; m < 8u && s->win_late; m++) {
        struct lkl_st_thread *top = 0;
        lkl_u32 worst = 0;

        for (i = 0; i < LKL_ST_THREADS; i++) {
            const lkl_u32 lost = s->th[i].samples[LKL_ST_QUEUED] + s->th[i].samples[LKL_ST_BLOCKED];
            if (s->th[i].tid != 0 && (top == 0 || lost > worst)) {
                top = &s->th[i];
                worst = lost;
            }
        }
        if (top == 0)
            break;
        ST_EMIT("ps5: stutter late-th %s:%u user_ms=%llu user_sib_queued_ms=%llu linux_ms=%llu queued_ms=%llu blocked_ms=%llu off_ms=%llu", st_name(s, top->tid), top->tid,
                SMS(top->samples[LKL_ST_USER]), SMS(top->user_sib_queued), SMS(top->samples[LKL_ST_LINUX]), SMS(top->samples[LKL_ST_QUEUED]), SMS(top->samples[LKL_ST_BLOCKED]),
                SMS(top->samples[LKL_ST_OFF]));
        top->tid = 0;
    }
    for (m = 0; m < 10u && s->win_late; m++) {          /* where the late frames' user time went */
        struct lkl_st_pc *top = 0;
        char name[96];
        lkl_u64 off = 0;

        for (i = 0; i < LKL_ST_PCS; i++)
            if (s->pc[i].n != 0 && (top == 0 || s->pc[i].n > top->n))
                top = &s->pc[i];
        if (top == 0)
            break;
        name[0] = '\0';
        if (out->module == 0 || out->module(ctx, top->tid, top->rip, name, sizeof(name), &off) != 0)
            name[0] = '\0';
        ST_EMIT("ps5: stutter pc %s:%u rip=%llx %s+%llx ms=%llu queued_ms=%llu sib_queued_ms=%llu", st_name(s, top->tid), top->tid, (unsigned long long)top->rip, name,
                (unsigned long long)off, SMS(top->n), SMS(top->queued), SMS(top->sib_queued));
        top->n = 0;
    }
    for (m = 0; m < s->nworst; m++) {
        const struct lkl_st_frame_thread *t = &s->worst[m];

        ST_EMIT("ps5: stutter worst %s:%u user=%llu linux=%llu queued=%llu blocked=%llu:%s=%llx wait_ms=%llu:%s=%llx<-%s:%u", st_name(s, t->tid), t->tid, SMS(t->samples[LKL_ST_USER]),
                SMS(t->samples[LKL_ST_LINUX]), SMS(t->samples[LKL_ST_QUEUED]), SMS(t->samples[LKL_ST_BLOCKED]), st_cls_name[t->blk_cls], (unsigned long long)t->blk_obj, MS(t->ns),
                st_cls_name[t->cls], (unsigned long long)t->obj, st_name(s, t->waker), t->waker);
    }
}

void
lkl_st_tick(struct lkl_st *s, lkl_u64 now_ns, const struct lkl_st_out *out)
{
    lkl_u64 head = __atomic_load_n(&s->whead, __ATOMIC_ACQUIRE), lhead = __atomic_load_n(&s->lhead, __ATOMIC_ACQUIRE);
    unsigned i;

    if (s->win_ns == 0)
        s->win_ns = now_ns;
    if (head - s->wtail > LKL_ST_WAITS) {
        s->win_lost += head - s->wtail - LKL_ST_WAITS;
        s->wtail = head - LKL_ST_WAITS;
    }
    for (; s->wtail < head; s->wtail++) {
        struct lkl_st_wait w;

        if (!st_wait_read(s, s->wtail, &w)) {
            if (__atomic_load_n(&s->wait[s->wtail % LKL_ST_WAITS].seq, __ATOMIC_RELAXED) <= s->wtail)
                break;                          /* still being written: next tick */
            s->win_lost++;
            continue;
        }
        s->win_waits++;
        st_edge_add(s, &w);
    }
    if (lhead - s->ltail > LKL_ST_LATES)
        s->ltail = lhead - LKL_ST_LATES;
    for (; s->ltail < lhead; s->ltail++) {
        const struct lkl_st_late_req *r = &s->late[s->ltail % LKL_ST_LATES];
        lkl_u64 end, len;

        if (__atomic_load_n(&r->seq, __ATOMIC_ACQUIRE) != s->ltail + 1)
            continue;
        end = r->end_ns;
        len = r->len_ns;
        st_late_frame(s, end, len);
    }
    if (now_ns - s->win_ns < LKL_ST_WINDOW_NS)
        return;
    if (s->win_late != 0 || s->win_waits != 0)
        st_print(s, now_ns - s->win_ns, out);
    for (i = 0; i < LKL_ST_PCS; i++)
        s->pc[i].n = 0;
    for (i = 0; i < LKL_ST_EDGES; i++)
        s->edge[i].tid = 0;
    for (i = 0; i < LKL_ST_BY; i++)
        s->by[i].tid = 0;
    for (i = 0; i < LKL_ST_THREADS; i++)
        s->th[i].tid = s->th[i].user_sib_queued = s->th[i].samples[0] = s->th[i].samples[1] = s->th[i].samples[2] = s->th[i].samples[3] = s->th[i].samples[4] = 0;
    s->win_ns = now_ns;
    s->win_waits = s->win_lost = s->win_late_ns = s->worst_ns = 0;
    s->win_late = s->nworst = 0;
}
