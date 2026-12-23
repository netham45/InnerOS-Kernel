/*
 * stutter_run.c - the stutter attribution's thread and inputs (stutter.h; LKL_PF builds): it samples the target threads every LKL_ST_SAMPLE_MS and prints the windows; the guest's wait
 * records arrive through host_operations.stutter_note and the display's late frames through lkl_stutter_late().  Always on: one sleeping kthread, no lease, no allocation.
 */
#include "stutter.h"

#if defined(LKL_PF) && LKL_PF
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_pf.h"
#include "lkl_proc.h"
#include "lkl_vec.h"
#include "vec_wrec.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
/* The guest kernel's mapping of a thread's user address (arch/lkl external_signals.inc); it takes the CPU only if free, so it can say -EAGAIN. */
extern int lkl_pf_resolve_user_pc(lkl_u32 tid, unsigned long pc, char *buf, unsigned int len, lkl_u64 out[3]);

static struct {
    struct lkl_st st;
    unsigned long tid;
    lkl_u32 stop, on;
    lkl_u64 now_ns;
} sr;

void
lkl_stutter_note_wait(const struct lkl_stutter_note *n)
{
    if (__atomic_load_n(&sr.on, __ATOMIC_ACQUIRE))
        lkl_st_note_wait(&sr.st, lkl_pf_now_ns(), n);
}

/* The display presented a frame that came `ms` after the one before it while it was animating (dev_gpu_scanout.c). */
void
lkl_stutter_late(unsigned int ms)
{
    if (__atomic_load_n(&sr.on, __ATOMIC_ACQUIRE))
        lkl_st_note_late(&sr.st, lkl_pf_now_ns(), (lkl_u64)ms * 1000000ull);
}

static int
sr_module(void *ctx, lkl_u32 tid, lkl_u64 rip, char *name, unsigned len, lkl_u64 *offset)
{
    static char path[256];
    lkl_u64 vma[3];
    const char *base, *p;
    unsigned i, tries;
    int e = -1;

    (void)ctx;
    for (tries = 0; tries < 3u && (e = lkl_pf_resolve_user_pc(tid, (unsigned long)rip, path, sizeof(path), vma)) != 0; tries++)
        (void)lkl_host_wait_ms(&sr.stop, 0, 1);
    if (e != 0)
        return e;
    for (base = p = path; *p != '\0'; p++)
        if (*p == '/')
            base = p + 1;
    for (i = 0; i + 1 < len && base[i] != '\0'; i++)
        name[i] = base[i] == ' ' ? '_' : base[i];
    name[i] = '\0';
    *offset = rip - vma[0] + vma[2];
    return 0;
}

static void
sr_sample_one(void *ctx, const struct lkl_stutter_thread *t)
{
    struct lkl_st_sample s;
    unsigned state, cls = LKL_ST_SYS;
    lkl_u64 obj = 0;

    (void)ctx;
    lkl_st_note_name(&sr.st, t->tid, t->comm);
    if (t->in_entry && t->kind == LKL_WREC_K_SYSCALL) {
        const int ia32 = t->nr >= LKL_WREC_NR_IA32;

        cls = lkl_st_class(ia32 ? t->nr - LKL_WREC_NR_IA32 : t->nr, ia32);
        obj = lkl_st_object(cls, t->a0, t->a1);
    } else if (t->in_entry && t->kind == LKL_WREC_K_FAULT) {
        cls = LKL_ST_FAULT;
        obj = t->a0;
    }
    switch (t->state) {
    case LKL_STUTTER_RUNNING: state = LKL_ST_USER; break;
    case LKL_STUTTER_QUEUED: state = LKL_ST_QUEUED; break;
    case LKL_STUTTER_OFF: state = LKL_ST_OFF; break;
    default:                            /* inside Linux: the calls that sleep are blocked, the rest is work */
        state = cls == LKL_ST_FUTEX || cls == LKL_ST_IOCTL || cls == LKL_ST_IO || cls == LKL_ST_POLL || cls == LKL_ST_SLEEP ? LKL_ST_BLOCKED : LKL_ST_LINUX;
    }
    s.t_ns = sr.now_ns;
    s.obj = obj;
    s.rip = t->rip;
    s.tid = t->tid;
    s.tgid = t->tgid;
    s.state = (lkl_u8)state;
    s.cpu = (lkl_u8)t->cpu;
    s.cls = (lkl_u8)cls;
    s.pad = 0;
    lkl_st_note_sample(&sr.st, &s);
}

static void
sr_line(void *ctx, const char *text)
{
    (void)ctx;
    lkl_printf("%s\n", text);
}

static void
sr_thread(void *unused)
{
    unsigned k = 0;

    (void)unused;
    while (!__atomic_load_n(&sr.stop, __ATOMIC_ACQUIRE)) {
        if (lkl_host_wait_ms(&sr.stop, 0, LKL_ST_SAMPLE_MS) != 2 || lkl_host_is_dead())
            break;
        sr.now_ns = lkl_pf_now_ns();
        lkl_proc_stutter_sample(sr_sample_one, (void *)0);
        if (++k >= 50u / LKL_ST_SAMPLE_MS) {            /* a late frame's samples must still be in the ring */
            static const struct lkl_st_out out = { sr_line, sr_module, (void *)0 };

            k = 0;
            lkl_st_tick(&sr.st, sr.now_ns, &out);
        }
    }
}

int
lkl_core_stutter_start(void)
{
    if (sr.tid != 0)
        return 0;
    __atomic_store_n(&sr.stop, 0, __ATOMIC_RELEASE);
    lkl_st_reset(&sr.st);
    __atomic_store_n(&sr.on, 1, __ATOMIC_RELEASE);
    sr.tid = lkl_core_host_ops.thread_create(sr_thread, (void *)0);
    return sr.tid == 0 ? LKL_ENOMEM : 0;
}

int
lkl_core_stutter_stop(void)
{
    if (sr.tid == 0)
        return 0;
    __atomic_store_n(&sr.on, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&sr.stop, 1, __ATOMIC_RELEASE);
    lkl_host_wake(&sr.stop);
    if (lkl_host_thread_join_bounded(sr.tid, 100) != 0)
        return LKL_EBUSY;
    sr.tid = 0;
    return 0;
}
#endif
