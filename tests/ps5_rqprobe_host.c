/* Host test of the stranded-endpoint watch's scheduler view (core/target/ps5/ps5_rqprobe.inc, included by ps5_pri.c; -DLKL_SMP=1 -DLKL_PRI_CEILING=680).  An independent model of the firmware's
 * layout (the literals of docs/PS5_SCHEDULER_RE.md, deliberately not the recipe IDs the code reads) fills a fake thread and a fake per-CPU scheduler block with random words; rq_td_probe /
 * rq_cpu_read must return exactly what the model says, for every CPU and every priority, never touch a byte outside the structures, and never write.  The hooks must be installed by the bind. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_fw_golden.h"
#include "ps5_pri.c"

int (*lkl_host_pri_hook)(void *td, int role);
unsigned int (*lkl_host_pri_apply)(void *td, lkl_u32 native_tid, lkl_s32 native_pid, struct lkl_host_priority *priority);
unsigned int lkl_host_pri_remote;
int (*lkl_host_cpu_hook)(int role, void *td, const char *name);
unsigned long long (*lkl_host_born_hook)(int path, void *creator_td, void *child_td, unsigned long long cookie);
int (*lkl_host_td_sched_read)(void *td, struct lkl_host_td_sched *out);
int (*lkl_host_rq_cpu_read)(unsigned cpu, unsigned pri, struct lkl_host_rq_cpu *out);
int lkl_printf(const char *fmt, ...) { (void)fmt; return 0; }
void lkl_host_threads_each(void (*fn)(void *, const char *, int, void *), void *arg) { (void)fn; (void)arg; }
void *lkl_host_thread_pin(void *td) { return td; }
void lkl_host_thread_unpin(void *proc) { (void)proc; }
struct lkl_host_operations lkl_core_host_ops;
void *lkl_host_curthread(void) { return NULL; }
struct lkl_ktask *vec_ktask_of(void *td) { (void)td; return NULL; }
int vec_ktask_registered(void *td) { (void)td; return 0; }

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
static void m_lock(void *td, int o, const char *f, int l) { (void)td; (void)o; (void)f; (void)l; }
static void m_unlock(void *word, int o, const char *f, int l) { (void)word; (void)o; (void)f; (void)l; }

#define TDSZ 0x700
#define RQSZ 0x5000

/* the firmware model: 10.60 raw layout, read from the image by hand */
#define M_PRI 0x3c4
#define M_BASE 0x3c2
#define M_USER 0x3c8
#define M_CLS 0x3c6
#define M_QPRI 0x3c0
#define M_RUNQ_CPU 0x602
#define M_PIN 0x13c
#define M_SLICE 0x658
#define M_SB 0x108
#define M_NR 0xe6
#define M_CMCLS 0x384
#define M_CMFL 0xee
#define M_OVR 0x10a
#define M_SET 0x60
#define M_BOUND 0x600
#define M_SAVED 0x608

static unsigned char td[TDSZ], rq[RQSZ];
static unsigned long long cpuset_a, cpuset_b;
static unsigned admit_mask;
static int admit_calls;
static int m_admit(void *t, int cpu, unsigned cpu_byte, int *flag)
{
    CHECK(t == td);
    CHECK(cpu_byte == td[M_RUNQ_CPU]);
    admit_calls++;
    *flag = 0;
    return (int)((admit_mask >> cpu) & 1u);
}

static unsigned long long rng_state = 0x9e3779b97f4a7c15ull;
static unsigned rnd(void)
{
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
    return (unsigned)(rng_state >> 16);
}
static unsigned short r16(const unsigned char *b, unsigned off) { return *(const unsigned short *)(b + off); }
static unsigned r32(const unsigned char *b, unsigned off) { return *(const unsigned *)(b + off); }
static unsigned long long r64(const unsigned char *b, unsigned off) { return *(const unsigned long long *)(b + off); }

static void test_cpu(void)
{
    unsigned it, cpu;
    static unsigned char before[RQSZ];

    for (it = 0; it < 2000; it++) {
        unsigned pri = it % 7 == 0 ? 1023u : it % 11 == 0 ? 1024u + rnd() % 8 : rnd() % 1024;

        for (cpu = 0; cpu < RQSZ; cpu++)
            rq[cpu] = (unsigned char)rnd();
        memcpy(before, rq, RQSZ);
        for (cpu = 0; cpu < 20; cpu++) {
            struct lkl_host_rq_cpu o;
            int rc;

            memset(&o, 0xa5, sizeof(o));
            rc = rq_cpu_read(cpu, pri, &o);
            if (cpu >= 16) {
                CHECK(rc == -1);
                continue;
            }
            CHECK(rc == 0);
            CHECK(o.summary == r64(rq, cpu * 0x88));
            CHECK(o.bits == (pri < 1024 ? r64(rq, cpu * 0x88 + 8 + 8 * (pri >> 6)) : 0ull));
            CHECK(o.cur == r64(rq, 0x4d30 + cpu * 16));
            CHECK(o.cur_pri == r16(rq, 0x4d38 + cpu * 16));
            CHECK(o.outstanding == r64(rq, 0x4cb0 + cpu * 8));
            CHECK(o.pending == rq[0x4ca0 + cpu]);
        }
        CHECK(memcmp(before, rq, RQSZ) == 0);                           /* read only */
    }
}

static void test_td(void)
{
    unsigned it, i;
    static unsigned char before[TDSZ];

    for (it = 0; it < 20000; it++) {
        struct lkl_host_td_sched o;
        unsigned long long all = 0xffffull, set, gate;
        unsigned cls;
        int bound, special;

        for (i = 0; i < TDSZ; i++)
            td[i] = (unsigned char)rnd();
        cpuset_a = ((unsigned long long)rnd() << 32 | rnd()) & 0xffffull;
        cpuset_b = ((unsigned long long)rnd() << 32 | rnd()) & 0xffffull;
        bound = (int)(rnd() & 1u);
        *(unsigned short *)(td + M_BOUND) = (unsigned short)((rnd() & ~1u) | (unsigned)bound);
        *(unsigned long long **)(td + M_SET) = &cpuset_a;
        *(unsigned long long **)(td + M_SAVED) = &cpuset_b;
        cls = (rnd() & 1u) ? 0x30u : 2u;                                /* classes the gate model covers without reading kernel text */
        special = 0;
        if (rnd() % 5 == 0) {
            cls = 0x40u;                                                /* a class the model does not cover: gate = 0 */
        } else if (rnd() % 7 == 0) {
            cls = 0;
            special = 1;                                                /* class 0 + the special flag: every CPU */
            td[M_CMFL] |= 0x20;
        }
        *(unsigned *)(td + M_CMCLS) = cls;
        admit_mask = rnd() & 0xffffu;
        memcpy(before, td, TDSZ);
        admit_calls = 0;
        memset(&o, 0xa5, sizeof(o));
        CHECK(rq_td_probe(td, &o) == 0);
        CHECK(memcmp(before, td, TDSZ) == 0);                           /* nothing written */
        CHECK(admit_calls == 16);
        CHECK(o.pri == r16(td, M_PRI));
        CHECK(o.base == r16(td, M_BASE));
        CHECK(o.user == r16(td, M_USER));
        CHECK(o.cls == r16(td, M_CLS));
        CHECK(o.qpri == r16(td, M_QPRI));
        CHECK(o.runq_cpu == td[M_RUNQ_CPU]);
        CHECK(o.pin == r32(td, M_PIN));
        CHECK(o.slice == r32(td, M_SLICE));
        CHECK(o.sched_bits == td[M_SB]);
        CHECK(o.nr_byte == td[M_NR]);
        CHECK(o.cm_class == cls);
        CHECK(o.cm_flags == td[M_CMFL]);
        CHECK(o.cm_ovr == (int)(short)r16(td, M_OVR) + (int)(short)r16(td, M_OVR + 2) + (int)(short)r16(td, M_OVR + 4));
        set = bound ? cpuset_b : cpuset_a;
        CHECK(o.cpuset == set);
        gate = cls == 0x40u ? 0ull : all;
        (void)special;
        CHECK(o.gate == gate);
        CHECK(o.admit == (unsigned long long)admit_mask);
    }
    CHECK(rq_td_probe(NULL, &(struct lkl_host_td_sched){ 0 }) == -1);
}

int main(void)
{
    static struct lkl_kimports ki;

    CHECK(ps5_fw_bind_golden() == 0);
    memset(&ki, 0, sizeof(ki));
    ki.thread_lock_flags_ = (void *)m_lock;
    ki.mtx_unlock_spin_flags_ = (void *)m_unlock;
    ps5_pri_admit_override = m_admit;
    ps5_pri_runq_override = rq;
    lkl_host_td_sched_read = NULL;
    lkl_host_rq_cpu_read = NULL;
    ps5_pri_bind(0x1000, &ki);
    CHECK(lkl_host_td_sched_read == rq_td_probe);                       /* the bind installs the hooks (SMP + ceiling) */
    CHECK(lkl_host_rq_cpu_read == rq_cpu_read);
    test_cpu();
    test_td();
    ps5_pri_runq_override = NULL;                                       /* a bind without a scheduler model: the per-CPU read refuses */
    ps5_pri_bind(0x1000, &ki);
    {
        struct lkl_host_rq_cpu o;

        CHECK(rq_cpu_read(0, 700, &o) == -1);
    }
    if (fails) {
        fprintf(stderr, "ps5_rqprobe_host: %d failures\n", fails);
        return 1;
    }
    printf("ps5_rqprobe_host: ok\n");
    return 0;
}
