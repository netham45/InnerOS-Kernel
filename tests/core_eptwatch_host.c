/*
 * Host test of the stranded-endpoint watch (core/entry/eptwatch.c): the stranded classes, the progress rules, the 10 s / 60 s / 300 s / 600 s ladder, the exact line and its length bound,
 * the forgetting of exited endpoints and the thread's lifecycle.  The sampler (lkl_proc_stall_sample) is a scripted mock.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/entry/eptwatch.c"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

struct lkl_host_operations lkl_core_host_ops;

static char ring[1 << 16];
static int longest, nrec;
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    char rec[2048];
    size_t l;

    va_start(ap, fmt);
    vsnprintf(rec, sizeof(rec), fmt, ap);
    va_end(ap);
    l = strlen(rec);
    nrec++;
    if ((int)l - 1 > longest)
        longest = (int)l - 1;
    if (strlen(ring) + l < sizeof(ring))
        strcat(ring, rec);
    return 0;
}
static void reset_ring(void) { ring[0] = 0; longest = 0; nrec = 0; }

/* the sampler mock: hands out `nscript` scripted samples once per call, advancing the cursor like the real one (cursor 0 again after the last) */
static struct lkl_ept_stall_sample script[8];
static lkl_u32 nscript, calls;
lkl_u32 lkl_proc_stall_sample(lkl_u32 *cursor, struct lkl_ept_stall_sample *out, lkl_u32 cap)
{
    lkl_u32 i;

    calls++;
    for (i = 0; i < nscript && i < cap; i++)
        out[i] = script[i];
    *cursor = 0;                                            /* one call is a whole lap */
    return nscript < cap ? nscript : cap;
}
int lkl_host_wait_ms_teardown(lkl_u32 *word, lkl_u32 val, lkl_u32 ms) { (void)word; (void)val; (void)ms; return 0; }
static int woke;
void lkl_host_wake(const void *word) { (void)word; woke++; }
static int joins, join_rc;
int lkl_host_thread_join_bounded(lkl_thread_t tid, lkl_u32 ms) { (void)tid; (void)ms; joins++; return join_rc; }
static int creates, create_fail;
static void (*created_fn)(void *);
static lkl_thread_t mock_create(void (*f)(void *), void *arg) { (void)arg; creates++; created_fn = f; return create_fail ? 0 : 9; }

static const lkl_u64 S = 1000000000ull;

static void
stranded(struct lkl_ept_stall_sample *s, lkl_u32 ntid)
{
    memset(s, 0, sizeof(*s));
    s->linux_pid = 2428;
    s->ntid = ntid;
    s->state = 1;                       /* asleep in the host kernel */
    s->oncpu = 255;
    s->in_entry = 0;
    s->phase = 4;
    s->have_uticks = 1;
    s->uticks = 97;
    s->have_wait = 1;
    s->wait_kind = 4;
    s->wait_obj = 0xffff8b3900001000ull;
    s->wait_chan = 0x1234;
    strcpy(s->comm, "ShadowOfTheTomb");
}

static int lines(const char *needle)
{
    int n = 0;
    const char *p = ring;

    while ((p = strstr(p, needle)) != NULL) { n++; p += strlen(needle); }
    return n;
}

static void
run_ticks(lkl_u64 from_s, lkl_u64 to_s)
{
    lkl_u64 t;

    for (t = from_s; t <= to_s; t++)
        ew_tick(t * S);
}

int main(void)
{
    lkl_u32 i;

    lkl_core_host_ops.thread_create = mock_create;

    /* lifecycle */
    CHECK(lkl_core_ept_watch_stop() == 0);                  /* never started */
    CHECK(lkl_core_ept_watch_start() == 0 && creates == 1 && created_fn == ew_thread);
    CHECK(lkl_core_ept_watch_start() == 0 && creates == 1); /* idempotent */
    join_rc = 1;
    CHECK(lkl_core_ept_watch_stop() == LKL_EBUSY && ew.tid != 0);
    join_rc = 0;
    CHECK(lkl_core_ept_watch_stop() == 0 && ew.tid == 0 && woke >= 1);
    create_fail = 1;
    CHECK(lkl_core_ept_watch_start() == LKL_ENOMEM);
    create_fail = 0;
    CHECK(lkl_core_ept_watch_start() == 0);

    /* a parked-user endpoint whose host thread sleeps: reported at 10 s, 60 s, 300 s, then every 600 s; one line per step */
    nscript = 1;
    stranded(&script[0], 7001);
    reset_ring();
    ew_tick(1 * S);                                         /* first sight */
    CHECK(nrec == 0);
    run_ticks(2, 10);
    CHECK(nrec == 0);                                       /* 9 s */
    ew_tick(11 * S);
    CHECK(nrec == 1 && lines("l=0 why=user tid=2428 ntid=7001 ShadowOfTheTomb st=1 cpu=255 ent=0 ph=4 age_ms=10000 ut=97 wk=4 wobj=ffff8b3900001000") == 1);
    CHECK(strstr(ring, "wchan=1234 nr=0") != NULL);
    run_ticks(12, 60);
    CHECK(nrec == 1);
    ew_tick(61 * S);
    CHECK(nrec == 2 && lines("l=1 why=user") == 1 && lines("age_ms=60000") == 1);
    run_ticks(62, 300);
    CHECK(nrec == 2);
    ew_tick(301 * S);
    CHECK(nrec == 3 && lines("l=2 why=user") == 1);
    run_ticks(302, 900);
    CHECK(nrec == 3);
    ew_tick(901 * S);
    CHECK(nrec == 4 && lines("l=3 why=user") == 1);
    CHECK(longest < 199);

    /* progress: user ticks moving restarts the clock */
    reset_ring();
    script[0].uticks = 98;
    ew_tick(1000 * S);
    run_ticks(1001, 1009);
    CHECK(nrec == 0);
    script[0].uticks = 99;
    run_ticks(1010, 1015);
    CHECK(nrec == 0);                                       /* each change re-arms: still under 10 s since the last one */
    run_ticks(1016, 1025);
    CHECK(nrec == 1 && lines("l=0 why=user") == 1 && strstr(ring, "age_ms=10000") != NULL);

    /* a thread on a CPU is executing guest code: never stranded, and its slot is dropped */
    reset_ring();
    script[0].state = 4;
    ew_tick(2000 * S);
    ew_tick(2100 * S);
    CHECK(nrec == 0 && ew_find(7001)->ntid == 0);

    /* inside Linux (entry frame, body phase): a guest-side sleep, not this watch's business */
    stranded(&script[0], 7002);
    script[0].in_entry = 1;
    script[0].phase = 3;
    ew_tick(3000 * S);
    ew_tick(3100 * S);
    CHECK(nrec == 0);

    /* waiting for a CPU token: the lease class, whatever the native state */
    stranded(&script[0], 7003);
    script[0].in_entry = 1;
    script[0].phase = 1;
    script[0].state = 4;
    ew_tick(4000 * S);
    ew_tick(4011 * S);
    CHECK(nrec == 1 && lines("why=lease tid=2428 ntid=7003") == 1 && strstr(ring, "ent=1 ph=1") != NULL);

    /* the phase moving (the token arrived) is progress */
    reset_ring();
    script[0].phase = 2;
    ew_tick(4020 * S);
    CHECK(ew_class(&script[0]) == 0 && ew_find(7003)->ntid == 0);

    /* an endpoint that exited disappears after a full lap */
    memset(ew.slot, 0, sizeof(ew.slot));
    ew.gen = 1;
    nscript = 2;
    stranded(&script[0], 7010);
    stranded(&script[1], 7011);
    ew.cursor = 1;                                          /* the mock returns to 0: a lap ended */
    ew_tick(5000 * S);
    CHECK(ew_find(7010)->ntid == 7010 && ew_find(7011)->ntid == 7011);
    nscript = 1;
    ew.cursor = 1;
    ew_tick(5001 * S);                                      /* lap 2 sees only 7010 */
    ew.cursor = 1;
    ew_tick(5002 * S);
    CHECK(ew_find(7010)->ntid == 7010);
    CHECK(ew_find(7011)->ntid == 0);

    /* a full table drops new samples, never evicts */
    memset(ew.slot, 0, sizeof(ew.slot));
    for (i = 0; i < EW_SLOTS; i++)
        ew.slot[i].ntid = 100 + i;
    nscript = 1;
    stranded(&script[0], 9999);
    ew_tick(6000 * S);
    CHECK(ew_find(9999) == (struct ew_slot *)0 && ew.slot[0].ntid == 100);

    /* the thread body ticks through the sampler until stop */
    memset(ew.slot, 0, sizeof(ew.slot));
    {
        lkl_u32 before = calls;

        ew.stop = 0;
        ew_tick(0);
        CHECK(calls == before + 1);
    }

    printf("core_eptwatch_host: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
