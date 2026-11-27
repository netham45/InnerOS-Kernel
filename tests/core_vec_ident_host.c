/*
 * core_vec_ident_host.c - the coherence protocol of the identity fast path (kernel/arch/lkl/kernel/ident_gate.h, compiled as is):
 * deterministic unit checks, then a concurrent model of the real system.
 *
 * The model: the "Linux state" is one monotonically increasing counter; every fast identity answer must be a value the state really had
 * at an instant inside the call (s0 <= answer <= s1, s0/s1 read before/after the attempt).  A single writer thread plays the CPU lease:
 * every hold is gate_open ... gate_close, and the state only changes inside a hold.  Reader threads are tasks, each with its own snapshot.
 * A refused reader behaves like a task taking the ordinary entry: it marks itself `want` (inside ident_read), blocks while the writer runs
 * a hold FOR it, and that hold publishes its snapshot before the close (the final release).  The writer also runs holds for nobody
 * (other tasks' syscalls, IRQs) that change the state: every snapshot is then stale.  The snapshot is touched by the reader and the
 * publisher only at different times (req/ack handshake), exactly like the kernel, so a TSAN build is meaningful.
 * Mutants of ident_gate.h are run by tests/core_vec_ident_mutation.py.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include <sched.h>
#include "ident_gate.h"

static int g_checks, g_fail;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; \
    if (g_fail < 40) fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

#define NT 4
#define ITER 150000

static unsigned long long gate = LKL_IDENT_GATE_INIT;
static unsigned long long state;            /* the modelled Linux state; changes only inside an open interval */
static struct lkl_ident_snap snap[NT];
static int req[NT];                         /* reader t waits for a hold of its own */
static int stop;
static unsigned long long hits[NT], refused[NT], bad[NT];

static unsigned long long rng_w = 0x9e3779b97f4a7c15ull;
static unsigned long long rnd_w(void) { rng_w ^= rng_w << 13; rng_w ^= rng_w >> 7; rng_w ^= rng_w << 17; return rng_w; }

static void publish_for(int t)
{
    unsigned v[LKL_IDENT_N];
    int i;

    for (i = 0; i < LKL_IDENT_N; i++)
        v[i] = (unsigned)state;
    lkl_ident_publish(&snap[t], lkl_ident_gate_stamp(&gate), v);
}

static void *writer(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&stop, __ATOMIC_SEQ_CST)) {
        int t, served = 0;

        for (t = 0; t < NT; t++) {
            if (!__atomic_load_n(&req[t], __ATOMIC_SEQ_CST))
                continue;
            lkl_ident_gate_open(&gate);                     /* the hold of task t's ordinary entry */
            __atomic_store_n(&state, state + 1, __ATOMIC_SEQ_CST);
            if (rnd_w() & 1)
                sched_yield();
            if (rnd_w() % 3 == 0)
                __atomic_store_n(&state, state + 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&snap[t].want, __ATOMIC_RELAXED))      /* the final release publishes for a task that asked */
                publish_for(t);
            lkl_ident_gate_close(&gate);
            __atomic_store_n(&req[t], 0, __ATOMIC_SEQ_CST);
            served++;
        }
        if (!served || (rnd_w() & 3) == 0) {                /* a hold for nobody: IRQ / another task's syscall */
            lkl_ident_gate_open(&gate);
            __atomic_store_n(&state, state + 1, __ATOMIC_SEQ_CST);
            lkl_ident_gate_close(&gate);
        }
        if (rnd_w() % 7 == 0)
            sched_yield();
    }
    return NULL;
}

static void *reader(void *arg)
{
    int t = (int)(intptr_t)arg, n;

    for (n = 0; n < ITER; n++) {
        unsigned long long s0 = __atomic_load_n(&state, __ATOMIC_SEQ_CST), s1;
        unsigned val = 0;
        int idx = n % LKL_IDENT_N;
        int r = lkl_ident_read(&gate, &snap[t], idx, &val);

        if (r == LKL_IDENT_OK) {
            s1 = __atomic_load_n(&state, __ATOMIC_SEQ_CST);
            hits[t]++;
            if (!(val >= s0 && val <= s1))
                bad[t]++;                                   /* an answer the state never had inside this call */
        } else {
            refused[t]++;
            __atomic_store_n(&req[t], 1, __ATOMIC_SEQ_CST);
            while (__atomic_load_n(&req[t], __ATOMIC_SEQ_CST))
                sched_yield();
        }
    }
    return NULL;
}

static void unit(void)
{
    static const struct { unsigned nr; int idx; } map[] = {
        { 39, 0 }, { 186, 1 }, { 110, 2 }, { 102, 3 }, { 107, 4 }, { 104, 5 }, { 108, 6 },
    };
    unsigned long long g = LKL_IDENT_GATE_INIT;
    struct lkl_ident_snap s;
    unsigned v[LKL_IDENT_N] = { 11, 22, 33, 44, 55, 66, 77 }, got = 0;
    unsigned nr;
    int i;

    /* the number table: exactly the seven, in the documented order, and the publisher's reverse map agrees */
    for (nr = 0; nr < 1024; nr++) {
        int want = -1;

        for (i = 0; i < 7; i++)
            if (map[i].nr == nr)
                want = map[i].idx;
        CHECK(lkl_ident_index(nr) == want);
    }
    for (i = 0; i < LKL_IDENT_N; i++)
        CHECK(lkl_ident_nr(i) == map[i].nr && lkl_ident_index(lkl_ident_nr(i)) == i);

    memset(&s, 0, sizeof(s));
    CHECK(lkl_ident_read(&g, &s, 0, &got) == LKL_IDENT_STALE && s.want == 1);   /* never published; the refusal asks for one */
    lkl_ident_gate_open(&g);                                         /* a hold: odd */
    CHECK(g == LKL_IDENT_GATE_INIT + 1);
    s.want = 0;
    CHECK(lkl_ident_read(&g, &s, 0, &got) == LKL_IDENT_BUSY && s.want == 1);    /* Linux is running */
    CHECK(lkl_ident_gate_stamp(&g) == LKL_IDENT_GATE_INIT + 2);
    lkl_ident_publish(&s, lkl_ident_gate_stamp(&g), v);              /* the final release of this hold publishes ... */
    CHECK(s.want == 0);
    CHECK(lkl_ident_read(&g, &s, 0, &got) == LKL_IDENT_BUSY);   /* ... but nothing is served until the close */
    lkl_ident_gate_close(&g);
    CHECK(g == LKL_IDENT_GATE_INIT + 2 && (g & 1) == 0);
    s.want = 0;                                                      /* (the BUSY reads above asked; a hit asks for nothing) */
    for (i = 0; i < LKL_IDENT_N; i++) {
        got = 0;
        CHECK(lkl_ident_read(&g, &s, i, &got) == LKL_IDENT_OK && got == v[i]);
    }
    CHECK(s.want == 0);                                              /* a hit asks for nothing */
    lkl_ident_gate_open(&g);                                         /* any later hold, even one that changes nothing, ... */
    lkl_ident_gate_close(&g);
    CHECK(lkl_ident_read(&g, &s, 2, &got) == LKL_IDENT_STALE && s.want == 1);   /* ... invalidates every snapshot */
    /* getppid == 0 and uid == 0 are valid answers: validity is the gate value, never a nonzero value */
    memset(v, 0, sizeof(v));
    lkl_ident_gate_open(&g); lkl_ident_publish(&s, lkl_ident_gate_stamp(&g), v); lkl_ident_gate_close(&g);
    got = 99;
    CHECK(lkl_ident_read(&g, &s, 2, &got) == LKL_IDENT_OK && got == 0);
    /* a snapshot published for an older stamp is not served under a newer gate (and the gate starts nonzero: a zeroed snapshot never matches) */
    memset(&s, 0, sizeof(s));
    CHECK(s.gen == 0 && LKL_IDENT_GATE_INIT != 0 && (LKL_IDENT_GATE_INIT & 1) == 0);
}

int main(void)
{
    pthread_t w, r[NT];
    unsigned long long th = 0, tr = 0, tb = 0;
    int t;

    unit();
    pthread_create(&w, NULL, writer, NULL);
    for (t = 0; t < NT; t++)
        pthread_create(&r[t], NULL, reader, (void *)(intptr_t)t);
    for (t = 0; t < NT; t++)
        pthread_join(r[t], NULL);
    __atomic_store_n(&stop, 1, __ATOMIC_SEQ_CST);
    pthread_join(w, NULL);
    for (t = 0; t < NT; t++) {
        th += hits[t]; tr += refused[t]; tb += bad[t];
    }
    CHECK(tb == 0);                         /* no answer the state did not have inside its call */
    CHECK(th > 0 && tr > 0);                /* the protocol is live: hits happen AND refusals happen (a vacuous pass proves nothing) */
    CHECK(th + tr == (unsigned long long)NT * ITER);
    printf("{\"test\":\"core_vec_ident_host\",\"checks\":%d,\"failures\":%d,\"hits\":%llu,\"refused\":%llu,\"bad\":%llu,\"final_gate\":%llu,\"exit\":%d}\n",
           g_checks, g_fail, th, tr, tb, gate, g_fail ? 1 : 0);
    return g_fail ? 1 : 0;
}
